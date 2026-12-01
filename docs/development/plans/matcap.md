# matcap: the material capture crash at load (guest)

Lead matcap, branch `fix/matcap` from org_integration `3a736a5bb`. Build: /O2 (`build\Opt` through `tools\lab-build.cmd`). Stage
`matcap` (base AIO `CS AB nfg`, the DXVK and Streamline DLLs and every `features/*/SKSE` folder copied in), deleted at the end.
Submodules untouched. No strings changed (the new log line is a developer log, not UI). The four changed .cpp files compile on
their own (cl with the unity build's flags, objects only).

The item is [dclf-open-defects.md](../dclf-open-defects.md), "Intermittent crash in DCLF's material capture during a load
(guest)", phase 1 lead B in [continuation-2026-12-01.md](continuation-2026-12-01.md).

## Commits

| Commit | Component | What |
| --- | --- | --- |
| `766896312` | DCLF | Material references taken under the material database's lock; a capture of a material with a vtable outside every module is logged and skipped |

## The crash (2026-11-19, build `2fcb06441`)

The CrashLogger file is gone. The run folder `C:\Modding\CS-AB\runs\1119-121120-nfg-guest-resize-s8r1` keeps the CS log:

- `[56164] [CRASH] first-chance exception 0xc0000005 at 0x1ffff (executing 0x1ffff)` at 12:12:42, about 6 s into the first load.
- Thread 56164 is the main thread (it logs `[Main tick] hooked the frame-job wait`). In guest on that build it also rendered, so the
  defect entry calls it the render thread. 48836 drew the loading screen and kept running for 30 s after the fault.
- The scanned stack had `MaterialPort.cpp:68` (`Capture(*a_material, ...)` in `PushCapture`) under `SceneCapture.cpp:707`
  (`pushMaterial` in `CaptureLeaf`). The code at those lines is the same today.

Executing `0x1ffff` is a virtual call through a bad vtable. `Capture`'s first virtual call is `GetFeature` (slot 6, `+0x30`). So the
material's first word pointed at memory whose `+0x30` held `0x1ffff`: a freed block, not a material in its destructor (a destructor
leaves the base class's vtable, which is valid code).

No other run has the signature. A scan of every run folder's CS log (12,091) for an execute fault at a low address found this one
and an unrelated navmesh crash (`1127-070619-...-window-resize-stress-taa`: `PathingRequest` on a tasklet thread, executing 0).

## Cause: a material read off a live property, then referenced

`CaptureLeaf` read `property->material` (in `CaptureProperty`), and `PushCapture` then took a count on it with a compare-exchange
that refuses zero. Nothing kept the material alive between the read and the count.

How the engine frees a material (AE, Ghidra):

- `BSShaderProperty::SetMaterial` (`0x14147bff0`) gets the database's copy (`FUN_1414f7790`, count taken under the database
  lock), **stores it at `+0x78`, then** releases the old one with `FUN_1414f7a40`.
- `FUN_1414f7a40` takes the database's `BSSpinLock` (AE `0x1435ef070`, id 415284; SE `0x143495c60`, id 528338), decrements
  `+0x8` with a locked decrement, and at zero removes the material from the database and deletes it, all under that lock.
- Texture-set swaps call `SetMaterial(material, true)` on the loading thread (`TESObjectREFR::Load3D`, `BipedAnim::UpdateParts3D`)
  and on the task-pool drain (`D:\Dev\engine-re\docs\development\engine\re\shaders-materials.md`, "Runtime texture-set swaps"). A
  material made unique by an earlier swap has count 1, so the next swap frees it.

So: a capture reads material M from a property; another thread's `SetMaterial` stores M2, releases M to zero and frees it; the
capture's compare-exchange then sees whatever the freed or reused block holds at `+0x8`. With a positive value it "takes" a count
and calls `GetFeature` through the block's first word. The count protocol itself is sound (the engine's decrement is locked, and a
count read at zero is refused). The hole is only the pointer's liveness before the count.

During a load the main thread captures whole subtrees: `CaptureAttached` for new category roots and mirror requests
(`FrameRequests.cpp`, "other threads attach and detach while the copy group runs"), and attach hooks on whichever thread attaches.
Other threads are still filling and swapping those subtrees. That is the window the 11-19 crash fits.

Not proven by a second crash: the hole is real and the timing fits, but no run reproduced it (below).

## The fix

`MaterialPort::TakeMaterial(property, expected)` reads `property->material` and takes the count while holding the database's
`BSSpinLock` (CommonLib's `BSSpinLockGuard`, the engine's own protocol). Under that lock a material read off a live property stays
alive until the count is taken:

- if the read sees the old material, its release has not run yet (the release needs the lock), so the property's count still holds it;
- if it sees the new one, `FUN_1414f7790` already counted it before the store.

Users:

- `CaptureLeaf` with pins (attach captures and leaf updates): for a Lighting or enabled-port property it takes the material first,
  builds the property record from that material (`CaptureProperty(property, material)`), then pushes its capture with the count
  (`PushHeldCapture`). So `CaptureProperty`'s reads of `materialAlpha`, the diffuse texture and the land blend are covered too.
- `ServeMaterialRequests`: compares with the requested material and takes the count in one step (`PushCaptureOf(property, expected)`).
- The transform writer's swap check (`MaterialWrites.cpp`) uses `PushCaptureOf(property)`.

`PushCapture(material)` stays for callers that own the material at the call (the write hooks, `NoteWritten`).

Diagnostic: `PushHeldCapture` checks that the material's vtable lies in the executable's `.rdata`, or else in a committed
`MEM_IMAGE` page (a plugin's material port). If not, it logs `[DCLF] material capture: material ... has vtable ... outside any
module (freed before its reference was taken)` with the count and thread (first 8 times) and skips the capture. The common case is
one range compare. A freed block reused by another object would still pass, so it narrows rather than proves.

Cost: one more take and release of the database lock per captured Lighting material (its later release already takes it). The
lock covers a pointer read and a compare-exchange only; nothing else runs under it, so no lock order is added.

## Runs

All on stage `matcap` (the tree at `766896312`, before the org_integration merge), `CS_TEST_BACKGROUND=1`, run folders in
`C:\Modding\CS-AB\runs\1201-*-matcap-*`.

| Config | Runs | Outcome |
| --- | --- | --- |
| guest+resize | r1-r4, q | four "failed" on `expect.graph_frames` only (`cs.exp-height-fog` ran 24-34 frames, at least 60 expected; not this item, main handed it to the resize lead), shots fine; r4 crashed outside this item (below) |
| guest+menu-main-load | m1, m2 | passed |
| guest-interior | q | passed (coc into Dragonsreach and back) |
| guest-quick, native-quick, d3d11+quick | q | passed |
| native-d3d12-quick | q, q2 | q: shot lightness 159.8 against the reference's 124.2, the shot itself looks normal (bright midday); q2 the same (159.2). Not this change: the shot's grey mean is 104.9, against 103.7 and 105.2 in main's (`1201-013459-dir3-...`) and haze's passing runs of the same config; the reference (124.2) looks replaced recently (vis3's run at 23:01 compared against 159.2) |

Seven guest loads with the fix: no material capture fault, and no `[DCLF] material capture:` diagnostic line in any run. Before
the fix the crash came once in three 11-19 runs and never again in the lab's later guest runs, so a clean set of seven does not
prove the fix; the argument above does.

### A crash outside this item (r4)

`1201-013519-matcap-guest-resize-r4`, `crash-2026-12-01-01-36-01.log`, 726 frames into the world: a write to null in DXVK's
`ComPrivateData::insertEntry` (`com_private_data.cpp:168`) from `SetPrivateData` in `Vram::Debug::TagGameTexture`
(`src/Vram/Debug.cpp:204`), under the `BSShaderManager::GetTexture` hook, called from `LandscapeSeamsFix::Rebuild` on a TBB lane.
`TagGameTexture` reads and writes the debug name with `GetPrivateData`/`SetPrivateData` on a texture other threads can tag at the
same time (the hook runs on every thread that asks for a texture), and DXVK's private data store is not thread-safe. No entry in
the open-defects crash list (lines ~48-180) matches. Kept, not chased (one occurrence).

## What is left

- No reproduction either way. If the fault comes back with the fix in, the diagnostic line or a crash with a different stack will
  say which reader still reads a material it does not hold.
- Readers of `property->material` without a reference remain where the reader's thread owns the write (the write hooks,
  `OnLandBlendParams`, `PushPropertyWritten`). `NoteTexturesReplaced` reads materials under a root on the main thread with no
  reference; it runs after texture replacement, outside the load window here. A port's `CapturePort` reads the property only.
- The r4 private-data race in `Vram::Debug::TagGameTexture`: a mutex around the tag would close it. Belongs to the VRAM component.

## Proposed decision-log line

matcap (fix/matcap `766896312`): DCLF takes a material's reference under the engine's material database lock (AE id 415284,
SE 528338) wherever it reads a live property's material from a thread that does not own the write (pinning captures, material
requests, the transform writer's swap check). SetMaterial stores before it releases, and the release deletes under that lock, so
the material read is alive until counted. This closes the 11-19 load crash's window (a freed material's vtable). A vtable outside
every module is logged and skipped. Not reproduced in seven guest loads with the fix.
