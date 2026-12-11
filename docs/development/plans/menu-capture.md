# menu-capture: the DCLF capture traces native menus (2026-12-10)

Lead `menucap`, branch `feat/menu-capture` from `becd8aeb12` (decision 524). The report: in native Vulkan, menus with
elements or text missing, or drawn as white boxes. No capture from the user yet. The task: extend the DCLF capture so the
next capture taken with the menu on screen tells which way the menu went wrong.

## The native menu path, in short

GFx calls the GRenderer slots; in native mode every slot is CS's (`Scaleform/Renderer.cpp`). The recorder turns each call
into a `UiStream` command (`UiStream.h`), naming each texture a draw reads with a `Texture` command that copies its
`TextureInfo` (the raw view with a reference, format, size). GFx's textures are CS objects (`UiResources.cpp`) made
through the device `SetDependentVideoMode` gave (native mode's D3D11 device): images get their data at creation, glyph
cache rectangles (`Update`) and `Unmap` become uploads queued with the stream they belong to and applied on the render
owner before that stream's draws (`ApplyUploads`). The replay applies the commands to a `RendererState` and translates
draws into `Display` segments (`Command`: draw state, display texture indices). `Passes::Submit` picks the surface and
pipelines and runs the Interface anchor; its commit declares each texture's read (engine target, promoted exempt
texture, tracked texture, or untracked) and resolves its descriptor through `KeptBindings`/`GpuTextures`.

## Failure modes considered, and what the capture records for each

| Way an element goes missing or white | Where it would show |
|---|---|
| Texture never created or its Init failed (format, no device, CreateTexture2D or view failure) | `resources.csv` `made`, `failed`, `has_texture`, `has_view`; `textures.csv` `init_failure`; left-out draws "a draw of a texture without a view" |
| Texture made on another device (decision 522's class: a patched device handle sends CS's creates to the side device) | `native=0` (native mode did not make it) or `tripwire_wraps=1` (a handle wrapping another device's object) in `textures.csv`/`resources.csv`; the tripwire's "vtable slot ... leads to" lines in `capture.log` |
| Glyph cache update not reaching the texture, or arriving after the draw | per texture `updates`, `last_upload_stream` against the draw's stream (`upload_after_stream`), `pending_uploads`; `streams.csv` uploads applied per stream and the applied sequence; the PNG dump of the cache |
| Bind resolving to nothing (no binding, import pending or rejected) | `textures.csv` `binding` empty with `resolve_failure` (GpuTextures' own words); `segments.csv` refused with "a texture's view cannot be resolved" |
| Texture released or replaced while a stream names it | `cs_texture=0` (the GFx object is gone) with the stream's view still named; a changed view for the same `gtexture` across presents |
| Shader permutation, blend or mask state (white = texture sample skipped, solid fill, wrong alpha) | `draws.csv` `vertex_kind`, `pixel_kind`, `blend`, `stencil`, `stencil_ref`, `no_colour`, per-stage texture and sampler |
| Draw left out by the translation (video texture, lost data, no scratch image, fill-off before any fill) | `draws.csv` "left out" rows with the census reason |
| Display refused at BeginDisplay (no target, graph not set up, no video mode) | `displays.csv` refused rows |
| Segment refused or lagging (surface remade, pipeline building, stage not holding the client, other target) | `segments.csv` result, reason, lagged; pipelines without a draw signature |
| Stream dropped or calls lost (stray GFx calls, calls on a thread that produces no UI, streams finished vs replayed) | `summary.txt` "since start": streams finished and replays, stray and off-producer calls |
| Size or format mismatch (A8 stored as R8 on devices without VK_KHR_maintenance5's A8, BC formats) | `summary.txt` the device's format support (stored as, swizzle); per texture `native_stored_format`, `native_view_format`, `native_swizzle`, `native_ownership` |

## What was built

- `Scaleform/UiTrace.{h,cpp}`: the trace. Off, each hook is one relaxed atomic load. The capture arms it at the window's
  start for 3 presents; the replay and the graph path report streams, displays, draws, left-out draws, textures, segments,
  surfaces and resolutions; `Write` makes `ui/` (`README.txt`, `summary.txt`, `streams.csv`, `displays.csv`, `draws.csv`,
  `textures.csv`, `segments.csv`, `resources.csv`, `textures/*.png` and `textures/dumps.csv`).
- Dumps: the textures the traced draws read, glyph caches (A8) first, then textures with unresolved reads, then by draw
  count; at most 32 PNGs, 4096 px per side and 128 MiB raw. Read back through the UI's device (`DirectX::CaptureTexture`) on
  the render owner at the present that ends the trace; A8 written as grey from its alpha, BC decompressed.
- `UiResources`: a registry of live CS textures with a creation serial, how the data was last made, why the last Init failed,
  update and unmap counts and the last upload's stream; `CensusCsv`, `PendingUploads`, `ReadTextureState`;
  `ApplyUploads` returns its count and keeps the highest applied stream.
- `Native::ResourceFacts` gains ownership, promotion, graph ownership and the image's stored and view formats and swizzle.
- `Scaleform::DescribeCensus`: the census since start, with new counts of streams finished, replays started and GFx calls
  dropped on threads that produce no UI.
- Capture: `ui/` written at the trace's end (or at the window's end), each file noted in the manifest; skipped with a note
  outside native modes. Cancel drops the trace.
- `docs/dclf-test-build.md`: how a tester takes a capture with a game menu open.
- Config `tools/cs-test/configs/menu-capture.toml`: a capture in a full inventory and one in the journal.

## Validation

All on the RTX 5080, `native-vulkan+menu-capture` (runs under `C:\Modding\CS-AB\runs`):

- `1210-235448-menucap-native-vulkan-menu-capture-menucap-v2`: two captures. Inventory: 3 presents,
  90 draws drawn, 0 left out, 9 segments drawn, 0 refused, every display texture resolved (glyph cache 2048x2048 A8
  "promoted", the meter textures "untracked" with their own indices), 4 PNGs including the glyph cache with legible glyphs.
  Journal: 156 draws, 6 segments, all resolved, 5 PNGs. `tripwire_wraps` 0 and `native` 1 for every texture.
- The first run (deleted) showed two faults, fixed before v2: the journal capture never finished because the config's wait
  was in frames and the journal runs at about 800 fps (the waits are now `wait = "elapsed"`, 25 s), and the column for a
  foreign texture was `IsHandle`, which is true for every native texture (now `tripwire_wraps`: a handle that wraps an
  object). The README's swizzle legend used the wrong numbering; it now gives VkComponentSwizzle's and D3D12's.
- `d3d11+menu-capture` (`1210-235230-menucap-d3d11-menu-capture-menucap-d3d11`) as the reference: the same UI in both shots. Its manifest notes
  `ui: skipped: native modes only`. A menu opened by the test harness (`menu InventoryMenu=show`) has no item list in either
  mode; the trace shows GFx emits no draws for it, so it is not a render defect.

## Repro attempts

- The menus, text and glyph caches draw correctly in native Vulkan on this machine; nothing white or missing that plain
  D3D11 draws.
- A8 stored as R8: a build with `VkFormatRemapsFor` forced to remap A8 (uncommitted, reverted; stage `menucap-a8`, run
  `1210-235537-menucap-a8-native-vulkan-menu-capture-menucap-a8`). The log says `format 1000470001 is stored as 9`, the trace shows A8 "stored as 52, backend format 9, view
  swizzle 0x1124" and per texture `native_stored_format 9`, `native_swizzle 0x03010101` (0, 0, 0, r). Text, the inventory
  and the journal draw correctly. The remap alone does not reproduce the report; a driver that mishandles the swizzle is
  still possible, and the capture shows the remap if the user's device takes it.

## Decisions taken without the user

- The trace covers the window's first 3 presents, not the whole window: a menu's draws repeat every frame, and 3 presents
  include a repeated render's replay. Rows are capped at 40,000 draws.
- Dumps are written on the render thread at a present (one GPU wait), as a diagnostic cost paid only when a capture runs.
- No separate hotkey: the CS menu opens on top of game menus, and the capture starts two seconds after the CS menu closes
  with the game menu still open.
- The UI target before the menu pass is not dumped: the graph draws the UI later in the frame than any point the capture
  runs, and the screenshot already shows the frame after the UI.
