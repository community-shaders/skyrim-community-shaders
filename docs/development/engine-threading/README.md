# Engine threading maps

How Skyrim SE 1.5.97 and AE 1.6.1170 split work between the main thread, the serving thread's job lists, the render half and
other threads, and which of that state CS reads. Written 2026-11-29 for the read-window plan
([../plans/read-window-elimination.md](../plans/read-window-elimination.md)), which is the synthesis. Ids are Address
Library ids, written SE / AE. Each claim in the maps is marked verified (Ghidra, code, measurement, earlier doc) or inferred.

The maps' CS side is as of 2026-11-29: the engine-read window they describe was replaced by the copy group (decision 295,
[../plans/rw-stagea.md](../plans/rw-stagea.md)). Each map carries that note; the engine's side is unchanged.

| Map | Owner | What it covers |
|---|---|---|
| [cs-engine-reads.md](cs-engine-reads.md) | re-readwindow | Stage A: every CS read of live engine state off the game thread or after the game frame, the engine-read window and its leases, the measured overlap of the window with the engine's jobs, the update's write-order map |
| [main-loop.md](main-loop.md) | map-mainloop | Main::Update's timeline with every wait, the serving thread, stage events, task queues (BSTaskPool, tasklets), decoupling options |
| [animation.md](animation.md) | map-animation | the animation jobs, the behavior graph update and generate, bone world transforms, skin palettes, the 3D-work mask |
| [scenegraph-culling.md](scenegraph-culling.md) | map-scenegraph | NiNode world updates, attaches and detaches, culling and accumulation, the scene graph's locks |
| [physics-movement.md](physics-movement.md) | map-physics | Havok's world and its locks, character controllers, movement, ragdolls, node transforms from rigid bodies |
| [render-effects.md](render-effects.md) | map-render | render-side state game code writes or reads (stage events, frame counters, fades, decals, particles, sky, grass) |


Tools: [tools/re/README.md](../../../tools/re/README.md) (the id helper, Ghidra and run-data scripts). Raw dumps: `data/`
(`serving-lists-se-ae.md`, the seven lists with SE/AE ids; `physics/`, map-physics' job tables and decompiles). Ghidra over HTTP (GhidraMCP,
127.0.0.1:8089) has `read_memory`, `decompile_function`, `disassemble_function` and `get_xrefs_to`. Trap: the AE program sometimes
reports a function about 0x20 bytes from its Address Library entry, because it decompiles the containing function. Trust the ids.
