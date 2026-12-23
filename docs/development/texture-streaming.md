# Texture streaming

Game textures are the largest cost a save adds to the device heap. With streaming on, the engine no longer allocates most of them.
Each texture holds only the mips its surfaces need, and an object is drawn only once its base mips exist.

On by default, as the Texture Streaming feature (Utility) in the menu, which holds its settings. Turning it off takes effect after a restart, and `CS_DCLF_TEX_STREAM=0` or `=1` overrides it. It needs DCLF: with DCLF off or forced off, new loads stay the engine's.

## How it works

### Shells and windows

The engine needs its texture objects: it and CS keep the SRV pointer, read its description, and treat null as "not ready". A texture
is also loaded before anything knows which objects will use it, and a file can be shared by DCLF objects and native ones. So each
streamed file has two textures:

-   **Shell:** the texture and SRV the engine holds, with the file's real description and no storage. It uses DXVK's deferred storage.
-   **Window:** an ordinary texture holding mips `[top, last]`. It is created on a background thread with initial data, which is the
    call the engine's loader makes. So uploads, spill placement, defrag, attribution and DCLF's imports work as they do for any texture.

`D3D11ShaderResourceView::GetImageView` returns a shell's current window, so every native bind reads it. DCLF imports the window, keyed
by the shell. If something needs the shell's own storage (a `Map` or a copy), DXVK asks for the whole chain and uploads it. The census
found no such use, and the `needed their storage` count shows any that appear.

The hook is on the DDS loader (SE 75721, AE 77533), which vanilla and EngineFixes' replacement both call. It reads the header through a
stream of its own, because the engine's load needs its stream untouched. These stay the engine's:

-   anything but a block-compressed 2D texture with mips, larger than the base window
-   textures under `interface`, `sky`, `water`, `effects` and `cubemaps`
-   streams with no name to reopen

### Admission

A streamed view's `GpuTextures::Request` is answered once its base window exists, through two artifacts of DCLF's graph:

| Artifact | Requires | Runs on | Does |
| --- | --- | --- | --- |
| `TextureWindow` | Nothing | Streaming domain (2 threads, lowest priority) | Reads the file and makes the window. A newer revision replaces an unstarted one |
| `TextureGate` | `ReadyGateAtLeast(window, 1)` | Preparation | Queues the request for the import thread |

Until then the material stays unresolved, so `MainReady` holds its objects out (why = 1), as it did for a slow import.

Nothing else draws such an object, so it is a short hole until its base arrives, in every view: drawing its depth alone would show as a
flat silhouette of the empty G-buffer.

Anything else that binds a shell with no window (a direct CS bind, rarer texture slots) loads the base right there on its own thread.
That is the safety net, counted as `bound before their base`.

### Swaps

A new window supersedes the import as a DXVK relocation does: `NoteWindowChanged` → `RelocatedViews` → `FollowRelocatedTextures`. The old
window stays alive, held by the import's backing, until its last owner lets go. Objects never leave the set.

Grass follows swaps too: a bucket's row binds each texture's current window (`GrassTables.cpp`) and draws the old one until the new one binds.
Its shader tells complex grass by one texel of the diffuse's finest mip, which a coarser window does not hold, so the streaming worker reads that
texel from the file (`TextureStreaming::FileTexel`) and the row carries it.

Holders that do not follow swaps (tree LOD, landscape seams, frame textures, which all use `ResolveBinding`) pin their texture at
full resolution, and ask again until it is there.

### Failed loads

A window that could not be read or made leaves what was there. The worker asks for a missing base again about once a second, and for an
upgrade again after ten, until 8 loads in a row failed; then the texture stays as it is (`TextureStreaming::TriesAgain`). Meanwhile its
objects are drawn and read zero. Its import is rejected for now only: the window that arrives after a failure reaches the window
listener, which reopens the import (`GpuTextures::NoteViewChanged`) and names the view in `RelocatedViews`, so holders resolve again.

### Demand

One worker thread, `THREAD_PRIORITY_LOWEST`, ticks at 4 Hz. All demand is a **footprint**: log2 of the UV one screen pixel covers. It
needs no texture's size, so one value serves every texture of a material: `top = log2(largest side) + footprint`.

| Source | Footprint | Toggle |
| --- | --- | --- |
| Distance (the estimate) | The distance to the object's bounding sphere, or with the opt-in chunks to its parts (below). Walks the published tables with transforms a `FrameValues` producer posts for the worker. Not limited to the frustum, so most surfaces are ready when the camera turns to them | Use Distance |
| Feedback (the measurement) | One value per material from Lighting's colour pixel shaders, from `ddx`/`ddy` of the base UV, with `MipBias` and the anisotropy ratio | Use Shader Feedback |
| Grass | Every texture of live grass asks, on screen, for what a plant 4 bounding radii from the camera needs (1 radius with feedback off). Its colour shader's measurement asks for more when a plant is nearer | Measurement: Use Shader Feedback |
| Native binds | A shell bound on 4 ticks in a row (about 1 s) asks for full resolution, so engine-drawn objects look as they did | Always on |

Each texture keeps two demands, because they give up detail in different orders:

-   **On screen:** what feedback reported in the last 8 s, native binds, and the estimate for an object in view whose shader cannot report
    (Effect, water and particle shaders), which would otherwise blur on screen when estimates are pulled back.
-   **Distance only:** the estimates of everything else: surfaces out of view, or not measured yet.

A material measured in the last 8 s drops its estimates, since a wrong one would ask for more than any surface shows.

**The estimate's bound.** An object's estimate takes the distance to its bounding sphere's near side and one UV repeat across the sphere's
diameter. Inside the sphere that distance says nothing of how near the surface is, so there the object asks for nothing, unless feedback is
off. A merged mesh is one shape over a whole cell, so the camera is inside its sphere nearly everywhere, and it waits for its measurement: blurred
for a moment when it first comes into view.

**Chunks** (`CS_DCLF_TEX_MESH_CHUNKS=1`, off by default) estimate by part of a mesh instead (`TextureStreaming/MeshChunks.h`). A shape's capture
copies its positions and UVs, once per vertex buffer (`SceneRenderer/Gpu/MeshDetail.cpp`), and the streaming worker splits the triangles by place into
chunks of about 256, 64 at most, each with its box and its UV density. Each tick spends at most 100 ms on new meshes. The estimate takes every
chunk's distance and density, and the finest wins. Inside a box the surface counts as half the box's thinnest side away. Skinned and dynamic
shapes, and meshes whose chunks are not made yet, keep the sphere.

The finest of the two wins, after the budget's pull-back. The render thread's only part is a position, a direction and two ratios per frame, in a
commit hook.

**Feedback's path.** The shader writes a word per material slot in a video memory buffer, through a device address in the material row
(`EnginePorts/Textures/TextureFeedback.cpp`). Only one pixel in 64 writes, on a pattern that moves each frame. A word keeps the finest value of its epoch
(64 frames, the pattern's period) and holds the epoch in its high 16 bits, so the CPU never clears it. Writes are not atomic: a value lost to
a race comes back on a later frame. The colour epoch's last pass, `cs.dclf.texture-feedback-readback`, copies the words (256 KiB, and 4 KiB for grass) into its
run's region of a readback buffer. At the next colour commit of that run the copy is done, and the worker reads the newest such copy at its
tick. A surface reports when its word is of the copy's epoch, the one before or the one after (a later copy tearing the read). Nothing waits,
and no copy needs a fence or an order with the draws, since each word is valid alone. `dclf:tex-stats` logs how many copies the worker read
and how many frames old they were. Feedback is compiled in only when streaming is on, so a run without streaming keeps its shaders and
pipelines. Both toggles apply live; with Use Shader Feedback off the shaders still write and the worker ignores the words.

Feedback runs in every Lighting colour build, alpha-tested ones too. Most builds declare `[earlydepthstencil]` and test EQUAL against the Z-prepass,
so only visible fragments report. A `DCLF_LATE_DEPTH` build (`ShaderPrograms::LateDepthOf`) tests after shading, so its hidden fragments report too.
A surface whose UV does not change from pixel to pixel reports nothing: it would ask for full resolution to show one texel. Grass reports
in its colour builds, a word per bucket after the material slots. Other shaders stay on the estimate.

### Residency rules

-   Upgrades wait one tick, or start at once when 3 or more mips short. The furthest short go first, capped at `CS_DCLF_TEX_STREAM_RATE_MB`.
-   Downgrades need 2 mips of slack for about 5 s. Feedback is kept 8 s, so a surface out of view lets go about 13 s after it was last seen.
-   For about 8 s after the player changes place, what is not wanted goes at once, with no wait or slack, and what shaders reported of the last place is
    dropped. A place is a worldspace, or any interior: the engine's cities may share Tamriel, so a long teleport within one worldspace is not a change, and
    going from one interior to another is not one either. The plain wait covers both.
-   What is on screen upgrades first. An upgrade that does not fit the allowance waits. Over the allowance, the wait for a downgrade is off, and the
    largest surplus goes first, down to what is wanted.
-   A window's top has sides of whole blocks. The base window's largest side is at most `CS_DCLF_TEX_STREAM_BASE` (128), and above 32: Lighting
    treats 32 or less as "no texture".

### The budget

The worker fits the windows to an **allowance**: the video memory target less 2% of the budget, less everything that is not a window. The target
(`src/Vram/Target.h`) is the VRAM Budget feature's threshold, 80% of the driver's budget by default and without that feature, and 92% at most. Everything
that gives memory back reads the same one:

| Over the target | What it gives back |
| --- | --- |
| Cell unloading (`Features/VRAMBudget`) | The oldest cells the engine keeps cached. Nothing on screen changes, so what a step is expected to free is not asked of the windows too |
| Texture streaming | Detail, as below |
| `Vram/BlockTrim` | The allocator's empty blocks |
| ORG's mover on the shared blocks (native; `CS_ORG_DEFRAG`) | Free space inside blocks, where a block holds only read-only textures |
| DXVK's defragmentation (guest) | Free space in its chunks |

The windows are fitted to the 2% under the target at all times. The others start above the target and work until use is at that same point, so growing
windows do not set them off. System Direct3D 11 has no shells and so no streaming: there only the cells follow the target.

**Memory Limit** is a further limit on the same use, below the target. It cannot raise it.

**The quality floor.** Where everything else alone is at the target, the windows still get 10% of the budget, as long as that stays under 92% of the
budget in all. What is on screen also never steps down more than On-Screen Detail Offset. Use then stays above the target, since giving up every texture
would not bring it under either.

Each tick, `Policy::StepPullback` sums the bytes the windows would take at the current pull-back, with no build or VRAM reading involved, so it does not
wind up while the windows catch up:

1.  Over the allowance, it adds up to a mip per tick to the distance demand.
2.  Once no distance demand is left to give, it does the same to what is on screen, up to the **On-Screen Detail Offset** setting and only as far as it needs.
    The default is 1. At 0, what is on screen loads what it asks for, whatever the target.
3.  Under it, after 5 s, it steps back a quarter mip per tick while the step would fit 95% of the allowance.

So a load's spike, or a target lowered in the menu, takes distance first, and turning the camera moves a surface from one demand to the other.

On-screen demand is not capped by the allowance because everything else in the game can fill the driver's budget on a small card. Walking on the RX 6600 took what is not a window to about
5,380 MiB of a 5,700 MiB budget, so the allowance was 0, and every surface stayed at its base however long it was looked at.

**Measuring what is not a window.** It counts DXVK's own memory (used, in both heaps), the windows subtracted, plus what is outside DXVK (the driver's use
less DXVK's allocations), and the free space in the allocators' blocks. The free space in the blocks the windows live in counts only up to an eighth of
the windows' size: it grows as windows are given up, so counting all of it would take more from them each time. The driver's figures alone do not work:

-   AMD reports the device-local heap's use as the budget at most. Measured on an RX 6600, 580 MiB of new windows moved Vulkan's use by 58 MiB and
    Windows' adapter counter by 498 MiB.
-   While the use reads at the budget, what is outside DXVK cannot be read, so it keeps its last value. Taking the peak instead is wrong: each chunk DXVK
    frees looks like growth outside it. That collapsed the windows to their base 15 s after they fitted.
-   A rise in what is not a window counts within a second or so, and a fall takes tens of seconds, because a replaced window stays held for a while.

**Why the target does not go above the driver's budget.** The driver's budget is the heap less what other processes hold (2.1 GB of the RX 6600's 8 GB on a desktop with
DWM, an editor and a browser open), and Windows did not take that back from them. Dedicated memory stayed near 5.9 GB with 4 GB of windows wanted, so the
rest was in system memory whichever way it got there. Letting DXVK treat the heap's size as its budget gives the same frame rate and hides the overflow from
DXVK's figures, so there is no such override.

### On the render graph

With `CS_ORG_TEXTURE_STREAMING=1` a scheduled window is an ORG texture instead of a D3D11 one: ORG's allocator holds its memory,
DXVK wraps it with its mips as initial data so the shell still names it for native binds (no graph pass fills it), and Drawcall
Limit Fix reads it by its own descriptor index. The window artifact is GPU ready once the render thread installed it at its
next Present, and the texture gate waits for that. The policy, the controller and the switches above are unchanged. Synchronous builds (the safety net) stay
D3D11 windows, and the two kinds mix freely. Details: [engine/texture-streaming.md](engine/texture-streaming.md).

## What carries over from BasicRenderer

Whole-image mip windows with no sparse binding, upgrade settling, deferred retirement and artifact-gated readiness. Not its 4-mip steps,
its one-way ratchet, its per-sample feedback, its image-table indirection or its upload service. BasicRenderer has no budget and no distance
mode.

## What it costs

With streaming on, the game textures a save holds come to a fraction of the full set, and a standing view shows no frame time
difference against streaming off. Screenshots against streaming off differ only at moving objects' edges.

When the windows a scene wants do not fit the budget, what overflows into system memory costs frame time, by an amount that
depends on what the scene samples. On a small GPU, the On-Screen Detail Offset sets how far what is on screen may step
down, and so trades detail on screen for frame rate. A budget above the driver's own mostly brings distant detail back in, at
the cost of overflow. Loading a base window costs about a millisecond from a warm file cache.

## Design choices

-   **No disk cache.** A store of base windows would not pay for itself at about 1 ms per base from a warm file cache. A cold start
    on a slow disk has not been measured, and is what would change this.
-   **Native textures use the path too,** not only DCLF's objects. Without it, a native draw of a shared file would need a
    second full allocation or a "materialize" state.

## The memory report

The log says where file textures' memory is, in lines marked `[TextureReport]`: when use first passes the target, when it reaches a new
high by 1 GiB, once a change of place has settled, and at a diagnostic capture's start and end. It reads in this order:

-   **Streamed:** what the windows take, and why each has its size. `pinned to full size` is memory the budget cannot take back, and the next line
    names the code that pinned it.
-   **Windows alive:** a window no texture shows should go within a few frames. `LEFT BEHIND` counts those that did not: a leak, with their holders.
-   **Loaded whole:** what the engine loaded itself, by the reason streaming did not take it. Further copies of a file, and holder counts that
    differ from most, point at textures the engine let go of and something still holds.
-   **UNEXPLAINED:** what the allocator holds of windows, and of textures loaded whole, beyond the lists above. Large only while many are
    being released; if it stays, their memory is let go but never freed. A few MiB either way is rounding.

A leak shows as one figure that grows from report to report while the place stays the same.

## Switches and commands

| Name | Purpose |
| --- | --- |
| `CS_DCLF_TEX_STREAM` | The master, read at startup: `0` turns it off. Shells exist only from the first load |
| `CS_DCLF_TEX_STREAM_FULL` | Every window the full chain, made as the texture loads: the baseline. No policy, no feedback |
| `CS_DCLF_TEX_DISTANCE`, `CS_DCLF_TEX_FEEDBACK` | Override the menu's setting; `0` turns one off |
| `CS_DCLF_TEX_MESH_CHUNKS` | `1`: the estimate uses each mesh's own UV density, by chunk. Read at startup; off by default, since it copies each mesh's vertices once |
| `CS_DCLF_TEX_STREAM_BASE`, `_BUDGET_MB`, `_RATE_MB`, `_DISTANCE_SCALE`, `_VISIBLE_OFFSET` | Override the menu's tuning. A set budget also overrides `dclf:tex-budget` |
| `CS_DCLF_TEX_STREAM_DELAY_MS` | A delay before each background build. Shows what late windows look like |
| `CS_TEX_CENSUS` | The survey, which changes nothing: `dclf:tex-census` writes `texture-census-<n>.json` |
| `dclf:tex-stats` | Totals, in the log |
| `dclf:tex-distance=<0\|1>`, `dclf:tex-feedback=<0\|1>` | The demand's two sources |
| `dclf:tex-force=<top>` | Every window at this top, `-1` for the policy's choice. Still held to the allowance |
| `dclf:tex-budget=<MiB>` | Memory Limit, `0` for none |
| `vram-budget-limit` (a step), `CS_VRAM_BUDGET_MIB` | The budget the target is a share of, for every reader of it |
| `dclf:tex-offset=<mips>` | How far what is on screen may step down over the target |
| `dclf:tex-dump=<name>` | Every texture's state to `texture-<name>.tsv`, and in the log how many material views draw their shell's current window |

With cs-test, pass switches with `--set` (a typed key) or a config's `[env]`, for
example `CS_DCLF_TEX_STREAM_DELAY_MS=100`. A streaming-off baseline needs `CS_DCLF_TEX_STREAM=0`.

## Open questions

-   **Runtimes.** Checked on AE 1.6.1170 and SE 1.5.97. AE 1.7.104 has not been run, and DCLF supports it, so streaming is on there too.
    VR stays off.
-   **Other plugins.** Anything reading game textures directly lands on the storage fill, which is correct but stalls.
-   **Superseded holders.** `SharedBindings` keeps a superseded import, as it does after a relocation, so it holds that window's memory until it
    lets go. Most of its textures are held at base size.
-   **Swap cost.** Each swap costs a publication, and `FollowRelocatedTextures` scans the material slots. A view-to-slots index would
    remove the scan if it shows in profiles.
-   **The estimate's limits.** A material's own UV scale is not in it. Without chunks neither is the mesh's, and an object whose shader cannot report
    stays at what other demand gives it while the camera is inside its sphere.
-   **Feedback coverage.** Effect, water and particle shaders have none, so what is in view stays on screen's demand by the estimate alone, and the
    view test ignores occlusion.
-   **The budget in motion.** Fights, fast travel and long play on a small GPU are less tested than walks.
-   **Small buffers.** A shared block that holds one never empties. Textures the engine loads from files have blocks of their own, which the mover compacts (`org::MemoryGroup::StaticTextures`).
