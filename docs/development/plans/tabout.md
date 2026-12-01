# tabout: the tabbed-out window covered in tan

Lead tabout, branch `fix/tabout` from org_integration `712d160fe`. Build: /O2 (`build\Opt` through `tools\lab-build.cmd`). Stages
`tabout-rel` (the user's deployed `CS AB rel` folder, staged as an AIO) and `tabout` (this branch, base AIO `CS AB nfg`, the DXVK and
Streamline DLLs and every `features/*/SKSE` folder copied in), both deleted at the end. `PostChain.cpp` compiles on its own (cl
with its unity object's flags). `Upscaling.cpp` and `SwitchRegistry.cpp` already build outside unity. Submodules untouched. No
strings changed.

## The report

While the user was tabbed out, the game's window showed broken tan lines. They were playing the Release-profile build of
`b1b8a0842` (`CS AB rel`). Their last log (`CommunityShaders.log`, 2026-12-01 00:00) shows:
- native Vulkan (`CS_ORG_NATIVE=1`) on an RTX 5080;
- a 1920x1080 swap chain;
- FSR at quality 1, so the frame renders at 1280x720;
- DLSS-G switched on in the menu during the session;
- SDR output, though the swap chain format is R10G10B10A2.

The `[FGTEST]` lines show `unusable true` at times, which is the window state this item is about.

## Cause

`Upscaling::IsWindowUnusable()` is true while the window is minimized, unfocused, or being sized or moved. It gated:
- frame generation, the PCL markers and HDR's composite;
- the SDK upscaler: `PerformUpscaling` in `Main_PostProcessing`, and `fields.upscaler` and `fields.taa` in the post chain's
  description.

The render size does not follow the focus. `ConfigureUpscaling` keeps FSR's 1280x720 with ratios of 0.667. So, unfocused, the
frame renders at 1280x720 in the 1920x1080 targets and nothing upscales it. The engine's own dynamic-resolution upsample takes over
(native: `ISUpsampleDynamicResolution taken by its step` appears only in the unfocused run). Its result is a flat tan-grey image:
the world is gone, and the HUD and the blood splatter are drawn over it.

The broken image is in the frames themselves, not only what the window shows: cs-test's shots and PrintWindow grabs of the window
(PW_RENDERFULLCONTENT) show the same picture.

The flat colour looks like the upsample sampling a single texel: its `g_UpsampleParameters` row read as zero would clamp every UV
to (0, 0). That is inferred, not measured. The native upsample step (`EofTailSteps`, `SetId(up.rows, 0, ...)`) writes nothing when
the effect's constant table has no rows. Native is the only mode where it was seen, because guest and d3d11 got the foreground in
the unfocused runs on the Release build. See "Left" for why that path still matters.

Evidence, Release build `b1b8a0842` (stage `tabout-rel`), native Vulkan, FSR:
- run `1201-001752-...-tab1`: unfocused (48 of 48 `[FGTEST]` lines `unusable true`); all three shots and the window grabs are the
  flat tan image;
- run `1201-001936-...-tab1f`: the same run with `CS_UPSCALE_UNFOCUSED=1`, so the focus is ignored; the scene is normal.

## Fix

`fix(upscaling)`: the focus no longer suspends the upscaler.
- New `Upscaling::IsUpscalerSuspended()`: minimized, or being sized or moved. It is latched at Begin, as `IsWindowUnusable` is.
- `PerformUpscaling` and the post chain's `upscaler` and `taa` fields use it.
- `IsWindowUnusable()` keeps the focus, for what needs the foreground: frame generation (Reconcile, the hudless and tag
  preparation), the PCL markers, and HDR's composite in the D3D11 present hook.

An unfocused window is still on screen (a second monitor, or windowed). Lab runs have run every upscaler unfocused with
`CS_UPSCALE_UNFOCUSED=1` for weeks, in every mode, so the evaluate itself is fine there.

`CS_UPSCALE_UNFOCUSED=1` now ignores the focus only for frame generation and HDR.

New test switch `CS_TEST_UNFOCUSED=1`: the window counts as unfocused whatever has the foreground. A background lab run alone is
not enough: three of the five unfocused Release-build runs got the foreground anyway (`unusable false` throughout).

`test(cs-test)` adds two configs:
- `tabout`: `CS_TEST_UNFOCUSED=1`, `CS_UPSCALE_UNFOCUSED=0`, FSR, three shots over 20 s;
- `tabout-drag`: FSR and a 120-frame window drag, with a shot mid-drag.

It also updates the runner's comment and the README row.

## Runs after the fix (stage `tabout`, `712d160fe` + the fix, `CS_TEST_UNFOCUSED=1`, every `[FGTEST]` line `unusable true`)

| Run | Mode | Method | Result |
| --- | --- | --- | --- |
| `fix-nv` | native Vulkan | FSR | passed; scene normal in all three shots |
| `fix-guest` | guest | FSR | passed; normal |
| `fix-d3d11` | d3d11 | FSR | passed; normal |
| `fix-d12` | native D3D12 | FSR | passed; normal (shot c has combat motion blur, as the focused runs do) |
| `fix-nv-dlss` | native Vulkan | DLSS | passed; normal |
| `ups-fix` | native Vulkan (`upscalers`, CS_UPSCALE_UNFOCUSED=1) | each | passed; the four shots normal |
| `realtab` | native Vulkan (`fg-dlss`, focused, CS_UPSCALE_UNFOCUSED=0) | FSR + DLSS-G | passed; see below |

`realtab` is the user's case: a real focus change, with no keys sent. A focused `fg-dlss` run turned DLSS-G on (presented x2). Four
seconds after `[FGTEST]` showed `active true`, a new Notepad took the foreground. From then on the `[FGTEST]` lines read
`unusable true`. DLSS-G stopped generating and fell back to passthrough presents (`DLSS-G stopped generating: presenting 1 (was
2)`), and the frame went on at 130 to 200 fps. The window grabs over the next 12 s (the world, the CS menu, the Journal and
Dragonsreach after the coc) all show normal frames: no tan.

## Left

1. **Window drag loses the device on native Vulkan (not this item; a separate lead).** On the Release build, the stock
   `native-vulkan+window-drag` config (`drag:1280x720:30`) loses the device. Run `1201-004004-...-wdrag-rel`, log times:
   - 00:40:08.812: drag step 0;
   - 08.852: `swap chain resized to 1878x1056`;
   - 08.853 to 08.911: three engine resizes, 1856x1044 to 1792x1008;
   - 08.920: `Vulkan timeline(idx=10): the device looks lost`;
   - 08.957: `Vulkan device fault: invalid write at 0x2505120000`.

   That is about 110 ms after the drag starts. `tabout-drag` loses the device the same way with FSR (run `drag-rel`, fault
   address 0x0), TAA (`drag-rel-taa`) and DLSS (`drag-rel-dlss`), so it is not the upscaler. On this branch's build
   (`712d160fe` + the fix), run `1201-011743-tabout-native-vulkan-window-drag-wdrag-fix`, it still happens:
   - 01:18:25.746: drag step 0;
   - 25.759 to 25.820: engine resizes, 1899x1068 to 1814x1020, with the swap chain following;
   - 25.829: `the device looks lost`;
   - `invalid write at 0x0`.

   That is 83 ms after the drag starts.
2. **The native dynamic-resolution upsample** (`EofTailSteps` in NativePost.inl) produced the flat image. After this fix it runs
   only while the window is minimized (nothing shows) or being sized or moved, so it is no longer seen tabbed out. Whether it is
   right during a drag could not be checked, because drags lose the device (item 1). A check once item 1 is fixed:
   `native-vulkan+tabout-drag` and the `dragging` shot. If it is still flat, give the upsample `ExplicitRows(1)` when the
   effect's table is empty.
3. Frame generation stays off while unfocused, as before. DLSS-G needs the foreground. FSR-FG unfocused was not changed.

## Decisions

- The focus gates frame generation, PCL and HDR only, not the upscaler. Minimized and size/move still suspend everything.

Proposed decision-log line: `tabout: the tabbed-out window showed a flat tan frame because focus loss suspended the SDK upscaler while
the frame still rendered at its size; the upscaler now runs unfocused (IsUpscalerSuspended: minimized or size/move), frame
generation/PCL/HDR keep the focus gate; CS_TEST_UNFOCUSED + tabout configs. Check: native-vulkan/guest/d3d11/native-d3d12+tabout.`
