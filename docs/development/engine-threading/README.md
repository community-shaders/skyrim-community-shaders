# Engine threading maps

How Skyrim SE 1.5.97 and AE 1.6.1170 split work between the main thread, the serving thread's job lists, the render half and
other threads, and which of that state CS reads. Ids are Address Library ids, written SE / AE. Each claim in the maps is marked
verified (Ghidra, code, measurement) or inferred.

Where a map describes CS's side, it describes an older design (the engine-read window); each map says so at its top. The engine's
side holds.

| Map | What it covers |
|---|---|
| [update-order.md](update-order.md) | One update in order: Main::Update's waits and signals, the seven serving lists and their gates, who writes scene state when |
| [main-loop.md](main-loop.md) | Main::Update's timeline with every wait, the serving thread, stage events, task queues (BSTaskPool, tasklets), decoupling options |
| [animation.md](animation.md) | the animation jobs, the behavior graph update and generate, bone world transforms, skin palettes, the 3D-work mask |
| [scenegraph-culling.md](scenegraph-culling.md) | NiNode world updates, attaches and detaches, culling and accumulation, the scene graph's locks |
| [physics-movement.md](physics-movement.md) | Havok's world and its locks, character controllers, movement, ragdolls, node transforms from rigid bodies |
| [render-effects.md](render-effects.md) | render-side state game code writes or reads (stage events, frame counters, fades, decals, particles, sky, grass) |

Tools: [tools/re/README.md](../../../tools/re/README.md) (the id helper, Ghidra and run-data scripts). Raw dumps: `data/`
(`serving-lists-se-ae.md`, the seven lists with SE/AE ids; `physics/`, map-physics' job tables and decompiles). Ghidra over HTTP (GhidraMCP,
127.0.0.1:8089) has `read_memory`, `decompile_function`, `disassemble_function` and `get_xrefs_to`. Trap: the AE program sometimes
reports a function about 0x20 bytes from its Address Library entry, because it decompiles the containing function. Trust the ids.
