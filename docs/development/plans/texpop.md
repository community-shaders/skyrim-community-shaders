# texpop: ground texture flicker after loads, and land blending per run

Lead `texpop`, 2026-12-02, branch `fix/texture-pop` from `org_integration` 5e722c65d (`CS_SIM_SNAPSHOT=free`,
`CS_HAVOK_SPLIT=async`).

The user's report: textures on the ground in front of the player load in and then flicker once, and the blend between road
textures looks different from run to run, with more visible seams.

## How it was measured

- New config `texpop`: the autoloaded save with AI and combat off, a 150-frame burst from world-ready and three more while
  texture windows upgrade, `dclf:tex-stats` before and after a settled shot.
- A burst's spike tile was checked for what changed: per-tile sharpness (Laplacian variance) of the spike frame against the
  frames before and after. That separates a texture change on the ground from animation (the player's arm).
- Temporary logging (not committed) wrote each window install, each material slot's index change, each seam row's capture,
  and each main commit's skip counts.
- Base runs used the director's `dir3` stage (5e722c65d). The ground flicker shows best with the CPUs busy (a build, or
  two games at once).

## 1. Shader feedback works in every graph mode

`dclf:tex-stats` on the base build, about 5 s and 10 s after world-ready:

| Mode | Feedback reports (finer than distance) | Upgrades | Run |
|---|---|---|---|
| guest | 14,861 (7,605), then 17,121 | 462 | 1202-130901 tp-base-guest2 |
| native Vulkan | 13,229 (6,397), then 18,068 | 459 | 1202-131811 tp-base-native-vulkan |
| native D3D12 | 19,424 (9,908) | 453 | 1202-132001 tp-base-native-d3d12 |
| d3d11 | none: DCLF is not installed, so textures stay whole (the reference) | | 1202-124125 tp-base-d3d11 |

No mode failed a read or a build, and no texture was bound before its base. Nothing regressed.

## 2. The flicker after load-in: land seam rows dropped on every window swap

**What the flicker frame shows.** In guest, one frame where a broad patch of ground (the gravel layer near quad borders)
is softer and blended differently, then back. Tile sharpness of that frame falls to 52-70% of its neighbours
(1202-131117 f67, 1202-143145 f143, g-nohold-b f113). The same burst with `CS_DCLF_TEX_STREAM_FULL=1` (no window swaps)
had none (1202-131115).

**Cause.** Landscape Seams Fix blends each land quad with its neighbours' textures, which DCLF's seam capture binds per view
(`LandscapeSeams.cpp`). When a texture's window is upgraded, its import is superseded. The capture then dropped the binding
and asked for a new one, so the quad's seam row was invalid until the answer came. An invalid row draws the quad without its
seams, with the engine's vertex weights, for those frames. Material bindings already hold the old window meanwhile; the seam
capture did not.

Evidence from the logging (native Vulkan, 1202-134006 nvk-up-nohold): 414 seam rows went invalid on a supersede, over about
80 land quad slots, 3-6 captures each, between 1 s and 15 s after world-ready. With the hold (nvk-up-hold, same moment): 0
invalid, 1,562 held captures.

**Fix (2d55099e0).** The capture keeps the quad's last binding of the same view, marked pending, while it asks again, and
recaptures each frame until the answer arrives.

| Guest runs | Ground flicker in the first burst |
|---|---|
| Base (130452, 130901, 131117, 143145, 143146) | 4 of 5 |
| Fix, seam hold switched off (nohold-a, nohold-b) | 1 of 2 (nohold-b f113, 52%) |
| Fix (ctl-a, ctl-af4, late-a, late-b, 1202-145311 fin-tp-guest) | 0 of 5 |

**The other spikes are not this.** Native Vulkan and D3D12 bursts (and some guest ones) spiked at about 25-35 near the screen centre around
snapshot 235, 4 s after world-ready, under CPU load. The tiles that changed are the player's arm only (sharpness of the
ground unchanged); every main commit drew everything (no texture, pipeline or geometry skips). It is a one-frame animation pose
difference, not texture streaming. Runs 1202-140206 nvk-skip-a/b (f97, f102), 1202-131811 f98. Left open below.

Ruled out on the way: a late window upload in guest (installing windows one frame later changed nothing once the seam hold
was in), deferred or skipped materials (none), the Land Quad Build Fix (Ghidra: the repeat builds read only their own
quadrant; the fix changes nothing else).

## 3. The blend pattern per run

- **Settled, it does not vary.** The settled shot's ground in three guest runs (two streamed, one full chain) differs by a
  mean of 0.6-1.1 per channel in three regions. Native Vulkan and D3D12 agree with each other (1.1-1.4). Guest against native
  differs only because the third-person camera sits differently, not in the blend.
- **What varied is transient.** The seam rows above blinked off at quad borders while windows upgraded, which is when a run
  is first looked at.
- **And the height blend read the wrong detail (a62f24bb8).** Extended Materials' terrain parallax and height blend sampled
  all six layers' heights at the mip computed from layer 0's colour size. Layers differ in size, and with streaming each holds
  its own window (a 128 base window beside a full one), so the height blend between road and the layers next to it used the
  wrong detail until the windows matched, and the result depended on which windows had arrived. Each layer now takes the mip of
  the texture its height comes from (its displacement map with True PBR, its height map or colour alpha otherwise). This also
  changes d3d11 where a load order's layer textures differ in size, towards the correct mip.
- The land tangent decode (decision 329) is intended and unchanged.

## Commits

| Commit | Change |
|---|---|
| 2d55099e0 `fix(dclf)` | Land seam bindings hold across window swaps |
| a62f24bb8 `fix(extended-materials)` | Per-layer terrain height mips |
| (this commit) `test(cs-test)` | The `texpop` config and these notes |

## Checks

- `LandscapeSeams.cpp` compiled on its own (cl with the Opt flags, objects only).
- Final build (a62f24bb8, stage texpop): quick passed in d3d11, guest, native Vulkan and native D3D12 (shots match their
  references). `texpop` passed in guest (1202-145311: feedback 49,458 reports; its 20.8 spike is the arm, ground tiles 97-99%),
  native Vulkan (max spike 1.1) and native D3D12 (3.7).

## Left open

- **One-frame arm pose** about 4 s after world-ready under CPU load (spike 20-35 at the player's arm, native Vulkan, native
  D3D12 and guest). An animation or snapshot timing item, not texture streaming.
- **A new quad draws without seams until its build lane job binds them** (25ffe8574, move-stalls.md): one or two frames at a
  new cell's edge. Not seen near the player in these runs.
- The texture streaming doc's feedback coverage note stands: alpha-tested Lighting, grass and Effect shaders have distance
  demand only.

## Proposed decision line

**texpop: land seam rows hold across texture window swaps; terrain heights take each layer's own mip** ([texpop.md](texpop.md)).
Shader feedback works in guest, native Vulkan and native D3D12 (13-19k reports in 10 s, about 460 upgrades; d3d11 has no DCLF).
The ground flicker after loads was DCLF's seam capture dropping a quad's seam row whenever a borrowed land texture's window was
superseded (414 invalid rows over about 80 quads in one native load); it now holds the old binding until the new one arrives,
as material bindings do (guest ground flicker 4 of 5 base runs, 0 of 5 fixed). Extended Materials' terrain height blend used
layer 0's mip for every layer, which read other layers' windows at the wrong detail; each layer uses its own. Settled land is
the same run to run. Left: a one-frame arm pose after loads under CPU load (all graph modes).
