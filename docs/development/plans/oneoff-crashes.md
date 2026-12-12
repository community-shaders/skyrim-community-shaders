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

## 3. D3D12 crash in the Garbage job: the pin held the wrong node (crashsweep, 2026-12-11)

Run `1211-134623-cellfix-native-d3d12-cellrace150-fix-race150-lockstep-4`, 625 frames after world-ready. There is only Crash
Logger's log, no dump, and the stage was rebuilt while the game ran, so the log's CommunityShaders source lines are not used.
What follows rests on engine frames, raw return addresses, registers and stack slots.

| Frame | Id | What |
|---|---|---|
| 0 | AE 15208 +0x5E | BGSDecalManager: looks for a decal node among a node's children: `mov rdi,[rax+rcx*8]`, rax = 0x448059FA445C8844, two floats |
| 1 | AE 15212 +0x3F | picks that node: the geometry's parent, or for a skinned geometry its shader property's fade node (property +0x60, raw) |
| 2, 3 | AE 15723 | `NiAVObject::RemoveDecals`, recursive, on `Weapon (00013985)`, then its `BowMesh:0` (rdi) |
| 4 | AE 15660 +0x38 | detaches a part: calls RemoveDecals only while the part has a parent |
| 5-7 | AE 15661, 15659, 15656 | the biped's part removal, RemoveAllParts, `BipedAnim::Dtor` |
| 8 | CommunityShaders | between the destructor and AE 36477 +0x6A, which calls it directly: the detour on 15656, and `BipedRootLifetimeFix` has the only one |
| 9 | AE 36477 | the GarbageCollector's biped queue pop |

- **It is not the weapon bone lookup of section 2.** The node searched (rdx, rbp) was `0x198D13C6F80`, by then a `BSTriShape`
  named "trunk", a tree's. `BowMesh:0`'s parent was alive, so the node came from the skinned branch: the shader property's
  fade node, freed and reused.
- **What was freed.** The engine names the actor's 3D root, a fade node, in the shader property of every part it attaches
  (`BipedAnim::UpdateParts3D` AE 15678 and the weapon attach AE 15683 call `SetShaderFadeNode`, AE 105542, with the actor's
  `Get3D`). The skeleton root `NPC Root` sits below that fade node.
- **Who kept the rest.** The pin held `BipedAnim::root`, which is `NPC Root`, not the 3D root. The detour's frame holds
  `NPC Root`'s address, and the parent chain from the bow ends there: its own parent was already gone. Set3D gives the Garbage job the
  fade node, not `NPC Root`. When that came off the queue first, the fade node was freed and the pin kept the skeleton with
  the weapon attached. In vanilla the skeleton goes with it, the weapon loses its parent and 15660 skips RemoveDecals.
- **So decision 507's fix caused this one.** `held_below_root` is 0 in every run of 2026-12-11 that has the counter, so no other
  holder was involved. The state is routine (2 to 9 `weapon_lookups` in each lockstep probe flight), but only a skinned weapon (a bow)
  reads the fade node, and the read faults only once the memory has been reused.

**Fix.** The pin takes both roots the destructor reads: the 3D root, which is the nearest fade node at or above `BipedAnim::root`,
and `BipedAnim::root` itself. The walk up is safe because Set3D holds the old 3D while it calls `SetBiped`, and it stops at the
fade node because the 3D may still be attached to its cell. The exit report adds
`fade_node_reads`: destructors where the pin was the 3D root's last reference and a skinned weapon named that root, which is
this crash's state, now with the node alive. `no_fade_node` counts pins that fell back to the skeleton root, and
`skeleton_detached` last references whose skeleton had been taken off the 3D root (0 so far, so the second pin is a precaution).

**Checked in one flight** (`1211-185516-crashsweep-fix-native-vulkan-cellfly-cs-diag-fly`, native Vulkan, RX 7800 XT): a
diagnostic build gave half the bipeds the old pin, by address, and logged each destructor.

| Pin | Destructors with an attached weapon | 3D root no longer above the skeleton |
|---|---|---|
| skeleton root only (old) | 240 | 18 |
| 3D root and skeleton root (new) | 225 | 0 |

So the old pin left weapons attached under a skeleton whose 3D root was gone, about once in 13. Two of those 18 were bows
(`0003B562`, on `WeaponBow`), which is the crash's state; by the path above the decal removal then read the
freed node, and the game did not crash, presumably because the memory had not been reused yet. With the new pin, every skinned weapon logged here and in an earlier diagnostic flight named the
pinned 3D root in its shader (13, among them `0003B562` six times and `00013985`, the crash's bow, three times), so the pin holds
the node that the decal removal reads.

The fix's counters understate this: in every run with the new pin `weapon_lookups` and `fade_node_reads` were 0. With the 3D root
pinned, each armed biped's root still had at least one more reference at the destructor, from a holder that was not identified. It may be
section 2's holder.

**Still open.** The holder of section 2's bone, before there was any pin. This crash does not name it.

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
