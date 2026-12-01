# fginn: frame generation and graph epochs, and the FSR-FG startup hang

Lead fginn (phase 1, lead D of [continuation-2026-12-01.md](continuation-2026-12-01.md)), branch `fix/fginn` from org_integration
`cae25b66d`. Build: /O2 (`build\Opt` through `tools\lab-build.cmd`). Stage `fginn` (base AIO `CS AB nfg`, its DXVK and Streamline
DLLs and the `features/*/SKSE` folders copied in), deleted at the end. Submodules untouched. No user-visible strings changed. The
.cpp changes are comments only; the Opt build compiled them.

## Items

From [dclf-open-defects.md](../dclf-open-defects.md):
1. Frame generation is not separated from graph epochs: `Streamline::EvaluateFSRFrameGen` and the DLSS-G path do not call
   `Upscaling::SeparateFromGraphEpochs()` ([render-graph.md](../render-graph.md), "Hazard: external Vulkan work directly after a
   graph epoch").
2. FSR-FG hung once at startup (1 of 7 runs, a forced focus change in the same second as the swap chain recreate, no stacks).

## 1. Frame generation after graph epochs: covered by the frame's order

The hazard: a third-party Vulkan command buffer through DXVK's interop that runs on the GPU directly behind a graph epoch's
command buffer computed from the wrong descriptors on NVIDIA (black, garbage, then right, frame to frame). It was found with the
graph on descriptor heaps; DXVK work that binds image descriptors in between separates them.

What frame generation records, and where, from the code:

| Work | Guest | Native Vulkan | Native D3D12 |
| --- | --- | --- | --- |
| FSR-FG's prepare (`EvaluateFSRFrameGen`) | a pass in the UI stage's epoch (`ORGUpscaling::RecordsFrameGenInputs`, `cs_RecordFrameGenInputs`) | same | same (D3D12) |
| DLSS-G's inputs (`TagDLSSGResources`) | a pass in the UI stage's epoch (`cs_RecordDLSSGInputs`) | same | same (D3D12) |
| The interpolation | at `vkQueuePresentKHR`, inside Streamline's or FidelityFX's present | at the native present, on the submission thread | at the DXGI present, no Vulkan |

- **The inputs** are recorded inside an epoch's own list, as the upscalers' evaluates are in the post stage's. No command buffer
  of their own follows an epoch. The interop-ring paths below them run only when `ORGUpscaling` is inactive. In a graph mode that is
  never: `Port::On()` is the graph mode, and a failed setup is fatal (`ORGUpscaling::Setup`). The runtime is active only in a
  graph mode (`RenderGraphRuntime::Initialize` refuses `CS_ORG=0`, and `GuestMode()` is false only then), so the ring and epochs
  never meet.
- **Guest's interpolation** runs after two separators:
  - `FrameAnchors::SetLateEpochHook` runs `SeparateFromGraphEpochs()` after every late anchor's epoch (`FrameAnchors.cpp`,
    `runtime.AfterEmission(a_state.lateHook)`). The late anchors are PostProcessing, Upscale, Tonemap, FrameGeneration,
    Present, Overlay, HDROutput, Capture, Interface, ImageSpace, EngineDraws and EngineCopy: everything from the post chain on.
  - DXVK's presenter blit (`DxvkSwapchainBlitter`) is a draw that binds sampled-image descriptors (`bindResources`, `cmdDraw`),
    with no copy path. It runs before every `vkQueuePresentKHR`, where Streamline's DLSS-G and FidelityFX's swap chain do their
    work.
- **Native Vulkan** has no DXVK to separate with: the present follows the graph's last list directly. Native's upscalers
  (DLSS, FSR, XeSS) record inside the graph's lists, which is a closer neighbour than the next command buffer, and are clean. The
  graph binds descriptor buffers or sets there (`ci.vulkanBindingModels`), never heaps, and the hazard was seen with heaps.
- **Native D3D12** runs no Vulkan work.

So no call is needed. The stale comments now say why (`Streamline.cpp`, `Upscaling.cpp`), and render-graph.md's "Where it applies
today" lists frame generation as covered by the order.

### Runs in motion at the inn

New configs `fginn` (FSR-FG) and `fginn-dlss` (DLSS-G): `coc RiverwoodSleepingGiantInn` at 20:00 with AI on (combat AI off),
DLSS upscaling, frame generation switched on, a steady `look` turn with a 120-frame burst in third person, first person with a
second burst, a pitch step and a turn back: about 40 s with frame generation on, then off. Improved Camera is off (its head pops
in for an update in first person, a known defect, which the first guest bursts showed). Foreground, exclusive,
`CS_TEST_KEEP_DISPLAY_ON=1`.

The bursts see the rendered frames only. The generated ones were sampled with `tools/cs-test/wingrab.py`: a GDI BitBlt of the
window's client area at about 30 grabs a second for 70 s from the `fg` shot on, about 2,000 grabs a run, stats per grab and the
odd ones saved (a black or white share over 20%, a mean luma jump over 6 that comes back, or a change three times the recent
median). The display composes at 144 Hz while 340-390 frames a second are presented, so the grabs are a random sample of
presented frames, about half of them generated.

| Mode | Method | Runs | Frame generation | Grabs | Result |
| --- | --- | --- | --- | --- | --- |
| guest | FSR-FG | g-fsr2, g-fsr3 (crashed, see below), g-fsr4, g-fsr5 | x2, ~370 FSR-FG presents/s | 1,806 / 816 / 1,993 / 1,597 | clean |
| guest | DLSS-G | g-dlss1 (crashed), g-dlss3, g-dlss4 (g-dlss2, g-dlss5 crashed at the load, before FG) | "presenting 2 frames", 340 shown | 658 / 2,011 / 2,014 | clean |
| native Vulkan | FSR-FG | nv-fsr1, nv-fsr2, nv-fsr3 | x2 | 2,097 / 2,112 / 2,082 | clean |
| native Vulkan | DLSS-G | nv-dlss1, nv-dlss2, nv-dlss3 | x2 | 2,216 / 2,200 / 2,196 | clean |

- No grab had more than 0.7% black pixels or any saturated white; no frame alternated. The worst black share in every run is the
  scene's own shadow.
- The mean-luma jumps (2-7 a run) come once per turn: the candle-lit wall a step from the camera passing the view. The saved
  frames at each are normal (e.g. `g-dlss1` f00262, `nv-dlss2` f00438).
- The bursts' flicker scores are the turn past that wall and the crowd, not breaks: their kept frames are normal. Guest's
  scores are about twice native's (first-person burst 820-1,130 flickering tiles against 120-380, change 8-9 against 4) because
  the same `look` counts turn guest's camera faster: a turn takes about 4 s in guest and 11 s in native (the luma jumps' period).
  The first guest runs also had Improved Camera on, which draws the player's helmet in one frame and not the next (`g-dlss3`
  turn-b f069/f070); the configs now turn it off. `g-fsr5`, with it off, scores the same and its kept frames are normal.
- Guest FG-off control (`fginn-nofg`, a local copy with the fg step off, not committed): g-nofg1..4, the same burst scores.

## 2. The FSR-FG startup hang: not reproduced

New config `fgboot`: FSR-FG and DLSS upscaling saved on, so the swap chain is wrapped at the first world frames, a shot and exit.
`stall_s = 60`, so a hang is dumped (the harness's `dump_before_kill`) and killed.

- 10 foreground boots (`gb1`-`gb6` guest, `nb1`-`nb4` native Vulkan): the harness focuses the window as it appears, about 20 s
  before the FSR-FG swap chain recreate (`[FrameGen] presentation request 1`), so not the original timing. All passed, x2
  generated.
- A focus change at the recreate (`tools/cs-test/focusflip.py`: Notepad started and switched to 0-0.75 s after
  the `presentation request 1` line, held 1-2 s, then a handback to the game; no keys):
  - 9 runs had it: `fb2`, `fb4`, `fd1`-`fd4` (guest), `fp1`-`fp3` (native Vulkan). The `[FGTEST]` lines turn `unusable true`
    0.6-0.9 s after the recreate line, so the focus left while the wrapped swap chain was being made and adopted. The handback
    failed in all 9 (`SetForegroundWindow` refused, even with the input attached), so the game stayed unfocused to the end: frame
    generation suspended, frames presented, the shot taken, a clean exit. No hang.
  - 12 more boots had the flip at the wrong moment (`fb3`, `fb5`, `fn1`-`fn3` triggered on a stale log; `fc1`-`fc4`, `fm1`-`fm3`
    with a Tk window that never took the foreground). All passed.
- 31 `fgboot` runs in all, no hang. Not reproduced; stopped there. If it recurs, `fgboot` with a focus change at the recreate is
  the reproduction (the flipper's trigger is the `[FrameGen] presentation request 1` line), and the harness dumps the stacks.

## Crashes outside the items (kept, reported to main; main queued both)

1. **Loading the save from the main menu, guest** (g-dlss2 04:15:21, g-nofg2 05:04:24, g-dlss5 05:54:23; FG not yet on in
   any): the main thread faults in `dxvk_d3d11.dll+0x20c71f`/`+0x20c723` (a write to a mapped address) while TruePBR logs landscape PBR sets; 4 ms later
   the thread that just took render ownership faults in `LandscapeSeamsFix::Reset` (`LandscapeSeamsFix.cpp:673`, the
   `loadedQuads` list), from `State::WriteCsEngineState`. Main matched it with one resize saw (`dxvk_d3d11+0x20C71B`).
   Runs `C:\Modding\CS-AB\runs\1201-041448-fginn-guest-fginn-dlss-g-dlss2`, `1201-050353-fginn-guest-fginn-nofg-g-nofg2`,
   `1201-055343-fginn-guest-fginn-dlss-g-dlss5`: 3 of 33 guest boots today, none of 21 native ones.
2. **The inn with AI on, guest, ~25 s after the coc** (g-dlss1 04:13:27, g-fsr3 04:38:19): an AI handler,
   `SkyrimSE+0x2F77A9` (ID 20122+0x79, `rbp` garbage) from ID 41453, actor Embry, on an `EngineJobs` host thread. 2 of 6 guest FG
   runs, 0 of 6 native, 0 of 4 guest without FG (not enough to tie it to FG). No match in the open-defects crash entries. Runs
   `1201-041200-fginn-guest-fginn-dlss-g-dlss1`, `1201-043652-fginn-guest-fginn-g-fsr3`.

## Quick passes

`d3d11+quick`, `guest+quick`, `native-vulkan+quick`, `native-d3d12+quick` (label `q`, background): all passed; the shots show
the save's scene in guest and both native modes; d3d11's is still in the fade-in at 60 frames (eye adaptation, as before).

## Changes

| Commit | Component | What |
| --- | --- | --- |
| `fbdfd8682` | ORG ports + native (Upscaling) | docs(upscaling): frame generation's comments say why it needs no separator |
| `f09c733e3` | misc (cs-test) | the `fginn`, `fginn-dlss` and `fgboot` configs, `wingrab.py`, `focusflip.py`, README rows |
| the notes commit | docs | render-graph.md's hazard section, the open-defects entries, these notes |

## Decision (proposed log line)

fginn: frame generation needs no SeparateFromGraphEpochs call: its inputs are passes inside the UI stage's epoch in every graph
mode, guest's interpolation runs at present behind the late-epoch separator and DXVK's descriptor-binding presenter blit, and
native's present follows graph lists on descriptor buffers, where its in-list upscalers are clean; checked at the inn in motion
(fginn/fginn-dlss, guest and native Vulkan, 3 runs each, ~2,000 window grabs a run, no corruption). FSR-FG startup hang not
reproduced in 31 fgboot runs, 9 with a focus change at the swap chain recreate; check: native-vulkan/guest+fginn(-dlss) with
wingrab.py, guest/native-vulkan+fgboot.
