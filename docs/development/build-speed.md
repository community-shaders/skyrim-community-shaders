# Build speed

What keeps the plugin's incremental builds fast, what it costs, and the rules that keep them fast. The settings live in
`cmake/BuildSpeed.cmake`.

## Where the time goes

- **Header parsing.** A Drawcall Limit Fix (DCLF) or render graph file spends most of its compile in the front end, and most of
  that in headers after the PCH: DCLF's own headers (most files include much of the tree), then OpenRenderGraph,
  ORGModuleServices, flecs, BasicRHI and the Vulkan headers. The rest is template instantiation (std, DCLF, ORG, magic_enum).
  Lowering the optimization level does not help. An ordinary feature file costs about a second of front end, a Menu file two.
- **Fan-out.** A few render graph headers (`RenderGraph/FrameAnchors.h`, `RenderGraph/RenderGraphRuntime.h`,
  `RenderGraph/Frame/FrameDescription.h`) are included, directly or not, by a few hundred files. An edit to one of them is most
  of a full build.
- **Contention.** Compiles running on every hardware thread each run several times slower than one alone, so a build's wall time
  follows its total CPU time.

## What the build does about it

1. **No module scanning** (`CXX_SCAN_FOR_MODULES OFF`, all presets). With `/std:c++latest` CMake would scan every source for
   C++20 module imports before compiling it: one more preprocessor pass per file. The plugin has no modules. It does not change
   the compiled code.
2. **Unity builds for DCLF and the render graph** (`SC_UNITY_BUILD`, on in `Dev-Fast` and presets that inherit it, off in the
   shipping, PR and Release presets). Sources under `src/Features/DrawcallLimitFix/` and `src/RenderGraph/` (`SC_UNITY_DIRS`)
   compile in batches of about 8 (`SC_UNITY_BATCH_SIZE`), in sorted path order, cut per directory two levels under `src/`. A hash
   of a file's path decides whether it starts a batch, so a file that is added or removed changes one or two batches; batches cut
   by count would all shift. Files with their own compile options or without the PCH stay alone. The rest of `src/` compiles one
   file per object. A one-file edit recompiles its batch, which takes about as long as the file alone did, because the batch
   parses its headers once.
3. **Render graph headers in the PCH** (`include/PCHRenderGraph.h`, all presets with the render graph). BasicRHI's `rhi.h`,
   OpenRenderGraph's most-included headers and ORGModuleServices' `GrowableBufferSet.h` are parsed once per build.
   `include/PCH.h` (upstream's) is unchanged. An edit to one of these headers rebuilds every object. In a build directory used
   to change them, configure with `-DSC_PCH_RENDER_GRAPH=OFF`: an edit to ORG's `RenderGraph.h` then rebuilds only the files that
   include it.
4. **`Frame/SegmentId.h`.** `RenderGraphRuntime.h` needs only the segment count from `FrameDescription.h`, so the segment list
   has its own header, and an edit to the description's fields rebuilds a few dozen files instead of a few hundred.
5. **The scene settings catalog ignores DCLF's files** as inputs. The generator skips that tree (`build_entries`), so a DCLF
   edit does not rerun it.
6. **The git state outside the PCH.** `Plugin.h` is in the PCH and only declares the build's commit and branch.
   `cmake/BuildInfo.cpp.in` defines them, so the first build after a commit compiles one more file, not all of them.

A one-file edit outside DCLF and the render graph still pays the catalog generator (several seconds before any compile) and the
link.

## For shipping builds

The shipping (`ALL`, `Release`), PR and CI presets do not use unity builds. They do get module scanning off and the larger PCH.

`ALL` and `Release` link with ThinLTO. It saves a few percent of the plugin's own CPU time per frame and adds a minute or two to
each link, so the presets for iteration leave it out.

CMake may leave `cmake_pch.hxx` with an old timestamp after a pull that changes the PCH's header list, so the PCH is not rebuilt
with the new header until something in it changes. Builds still work (each file includes the headers itself); to get the speed,
touch `include/PCH.h` once or delete `build/<preset>/CMakeFiles/CommunityShaders.dir/cmake_pch.*`.

## One build for several worktrees

A change that rebuilds everything (a new submodule pin, an edit to a header in the PCH) needs one full build, not one per
worktree:

1. Build one worktree with `tools\lab-build.cmd <worktree>`.
2. Check out the same commit and submodules in the next worktree. It may have commits or edits of its own on top.
3. `python tools/seed-build.py <built worktree> <next worktree> --replace` copies the build folder.
   It refuses while a build uses either folder, and when the next worktree's submodules lack files: a file checked out after the
   seed counts as changed, and everything that includes it is compiled again.
4. Build the next worktree. `--configure` is not needed, and keeps the copied objects. Don't pass `--fresh`: it deletes them. It compiles only what differs from the first, and `BuildInfo.cpp`. The step count starts at several
   hundred and drops to the real one within seconds, when the dependency checks turn out unchanged. Stop it when it goes on
   compiling files you didn't change. A dry run (`ninja -n`) can't tell: it ends at the CMake step.

The compiler writes absolute paths into the PCH, the objects and ninja's records, so a build folder normally works only where it
was made. `lab-build.cmd --configure` therefore runs the build through `tools/build-root.py`, which shows each build its own
worktree as `W:\`, on a drive letter that no other process sees. Build folders configured at their real path still build, but
can't be copied.

Paths in the PDB, in `__FILE__` and in compiler messages start with `W:\`. To step through sources in a debugger, map `W:\` to
the worktree in its source settings. Don't use `subst W:` for that while you build: `build-root.py` stops when the PC already has
a drive `W:`.

## Not done, and why

- **Batches of 16.** More name clashes, and each one-file edit would recompile twice as much for a small gain on header edits.
- **Unity builds for all of `src/`.** It would cut the full build further, but it needs renames in upstream files (for example
  `BaselineManager.cpp`'s `using namespace SKSE;` breaks every later file in its batch), which would conflict with upstream
  merges.
- **Taking `Buffer.h` and `Globals.h` out of the PCH.** Hundreds of files, most of them upstream's, rely on the PCH for them;
  each would need explicit includes.
- **Cutting `FrameAnchors.h`'s fan-out.** No single include edge carries much of it: DCLF's headers reach it through many paths,
  and many files include it directly because they use it.

## Rules for keeping it fast

- **Headers that DCLF's `Api/*.h` or other widely included headers include must not include `FrameDescription.h`,
  `RecipeTable.h` or other often-edited render graph headers.** Include the narrow header (`Frame/SegmentId.h`) or
  forward-declare. Check the fan-out with `ninja -t deps` before adding an include to a header included by hundreds of files.
- **Respect the include layers** (`tools/layer-rules.txt`, checked by `python tools/layer-check.py`; summary in `AGENTS.md`). A
  lower layer that includes a higher one also pulls the higher one's headers into every file that includes it.
- **Nothing that changes from commit to commit belongs in a header of the PCH**, also not through a generated header.
- **Do not add project headers to the PCH.** `include/PCHRenderGraph.h` takes only stable submodule headers, and none that include
  Vulkan's headers (volk must come first, and it hides Vulkan's exported functions, which `Features/Upscaling` calls).
- **File-local names in DCLF and `src/RenderGraph` must be unique within their batch.** Prefer names that say what they are
  (`kInputSlots`, `ContributorTable()`) over generic ones (`kSlots`, `Table()`, `State()`, `Resolved`) in anonymous namespaces,
  and qualify namespaces that a sibling file could shadow (`SceneRenderer::Engine::`, not `Engine::`, under
  `DCLF::Features::Shadows`). Adding a file can split or extend a batch, so a clash can appear in a neighbour you did not touch:
  rename the newer name.
- **A unity build hides a missing include** (an earlier file in the batch included it). The PR preset and CI build without unity
  and catch it; before pushing, a non-unity build of the files you changed is the check (`-DSC_UNITY_BUILD=OFF`).
- **Files that call Vulkan's exported functions directly** must not be batched (each batch starts with `volk.h`, which defines
  `VK_NO_PROTOTYPES`). Mark such a file `SKIP_UNITY_BUILD_INCLUSION`.
