# The engine's update order: who writes scene state, when

Main::Update's waits and signals, the serving thread's seven job lists, and what they mean for code that reads the scene graph.
Ids are SE / AE. [V-ghidra] was read in Ghidra, [V-meas] measured, [I] inferred. How CS reads around this order is in
`src/Snapshot/CopyGroup.h` and `src/Simulation/Publication.h`.

Main::DrawFrame, where CS captures, runs before the engine's animation jobs (list 3) end in about 99% of updates, in plain D3D11
too [V-meas]. A bone's local transforms are written there, while NPC bone world transforms follow in list 4's Cell animations and
the player's in list 6. So a reader at that point sees the previous update's world pose, whole. What does race it is
structural: the animation job attaches an actor's pending biped and armour 3D.

## Main::Update's waits and signals (SE 35565 / AE 36564)

[V-ghidra, both runtimes; offsets are from the function's start.]

| SE | AE | What |
|---|---|---|
| +0x286 | +0x29F | `StartFrameJobs` (SE 34553 / AE 35408; SE 34555 at +0x281 is the list clear): the serving thread starts the seven lists |
| | +0x2A7 | Main::UpdatePlayer (SE 35578 / AE 36581): `PlayerCharacter::Update`, the camera; sets main event 2 (AE 0x140733d99) |
| +0x2CC | +0x2E7 | `WaitForJobTask(0, 0x18)`: job event 0x18, set by "TES animation" (list 1) |
| +0x485..+0x4AF | +0x82F..+0x859 | `SetJobTaskEvent(1..4)` on the main thread's stage set: lists 1-3 may end |
| +0x509 | +0x8B3 | `WaitForJobTask(0, 1)`: job event 1, set by list 1's end (`Job_JobListEnd`, SE 38091 / AE 39046) |
| | +0x8E6..+0x9BF | late updates, the scene cull with the world camera (CS's portal walk runs here) |
| +0x5D2 | +0xA97 | Main::DrawFrame (SE 35556 / AE 36555): CS's capture, game frame, publish, pace |
| +0x5E8 | +0xAAD | `WaitForFrameJobs` (SE 34554 / AE 35409): joins all seven lists |

`SetJobTaskEvent(n)` (SE 68165 / AE 69514) sets event n of the calling thread's stage set (the main thread's set is "1", job
threads' is "0"); `WaitForJobTask(set, n)` (SE 68167 / AE 69516) waits on it. The events are manual reset and reset at the
update's start [V-ghidra].

## The seven serving lists and their gates

The serving thread runs the lists in order: each list's jobs, then the next list. A list's last entry waits for a main-thread
event, so the main thread paces the lists [V-ghidra: `JobListEnd` bodies]. Full job-by-job SE/AE ids
are in [main-loop.md](main-loop.md) and [animation.md](animation.md).

| List | Starts after | Ends at (waits for) | Writers of scene state in it |
|---|---|---|---|
| 1 Main update cells | StartFrameJobs | main event 1 (+0x82F) | TES animation (SE 38090 / AE 39045), Partial Terrain Manager Update (SE 38145 / AE 39102: LOD attaches) |
| 2 Main update player | list 1 | main event 3; "Wait Player Update 1" waits job 3 and main 2 | Actor update (SE 38094 / AE 39050) |
| 3 Main prepare render | list 2 | main event 4 (+0x859) | Actor movement (SE 38097 / AE 39053), **Player animation** (SE 38099 / AE 39055), **Actor animation** (SE 38098 / AE 39054, sets job 7), **Ragdoll animation** (SE 38108 / AE 39064, sets job 9), VM update, Combat and magic |
| 4 Main render scene | list 3 | main event 6 (8 in menu mode) | UI (SE 38088 / AE 39042, sets job 2), **Process lists** (SE 38113 / AE 39069) and low list helpers; then "Wait For Shadow Culling" (main 5); then **Cell animations**, **Ragdoll post physics**, IO (attaches) |
| 5 Main render 1st person | main 6 | main event 7 | Ref movement, Havok reset (SE 38129 / AE 39085), Post swap, Particles |
| 6 Main render end | main 7 | main events 8, 9 | **Non render-safe AI** (SE 38133 / AE 39089: the player's third-person 3D update, AE 40522, which waits main 7 before the first-person update), **Animated cell object update** (Havok to node transforms), Post process (Papyrus), Poll controls |
| 7 Main post render | list 6 | the end | **Face morphing**, Sky, Shared particles, Update grass |

Main events 5-9 come from the engine's render half: 5 after the shadow cull (`NiCamera::CalculateAndDrawShadowCasterLights`),
6 after RenderWorld, 7 after the first-person view, 8 after DrawInterface, 9 after Renderer::Unlock [V-ghidra]. In native CS
signals
5-9 itself at the update's seal (`SideEffects::AtSeal`).

## What that means for a copy point

- The engine's "render-safe" design is a pipeline. Lists 1-4 run beside the main thread's update and the render; lists 5-7
  hold every writer the engine considers unsafe beside the render (Havok's swap, the player's 3D update, the animated objects'
  node transforms, face morphing) until the render's stage events. The cooperative "3D-work mask" that defers structural edits
  is mapped in [animation.md](animation.md) F3.
- So a draw of update N reads: list 3's poses of update N if the job finished in time (else part of N-1), list 6's node
  transforms of update N-1 (the player's root, Havok-driven objects), and list 7's face morphs of N-1.
- **The only point in an update where no engine job writes scene state** is after `WaitForFrameJobs` (+0xAAD) and before the
  next update's `StartFrameJobs` (+0x29F), minus the main thread's own work there (Papyrus task queues, BSTaskPool drain,
  `PlayerCharacter` vfunc 0x5D0) [V-ghidra for the order; I for "no writer": other threads (loaders, Havok's own workers,
  SKSE plugins) are not bound by the lists].
- The point where "this update's" state is complete is the same point: after list 7. A copy taken there pairs exactly with
  the update's camera only if the camera is also taken there; today the camera is taken at the capture (+0xA97), and the
  engine's own draw pairs this update's camera with last update's list 6 transforms.
