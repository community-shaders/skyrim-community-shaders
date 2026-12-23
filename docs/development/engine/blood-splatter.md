# P5.5: the screen blood on the render graph

The BSBloodSplatterShader family (the blood splattered on the
screen when the player is hit, and its light flare) drawn by ORG, in the sky's and the water's pattern ([sky.md](sky.md),
[water.md](water.md)). Reverse engineered with GhidraMCP on SE 1.5.97 and AE 1.6.1170 (2026-11-10). The code is
`src/Features/DrawcallLimitFix/Features/BloodSplatter/`.

## RE

| Function | SE ID / addr | AE ID / addr |
| --- | --- | --- |
| BSBloodSplatterShader::SetupTechnique (slot 2) | 100265 / `0x1412d8bf0` | 106975 / `0x1414c18b0` |
| RestoreTechnique (slot 3) | 100263 / `0x1412d8b60` | |
| SetupGeometry (slot 6) | 100266 / `0x1412d8da0` | 106976 / `0x1414c1a60` |
| RestoreGeometry (slot 7) | 100267 / `0x1412d90d0` | |
| `Main::RenderScreenSplatter` (renamed in SE) | 100429 / `0x1412e4950` | 107147 / `0x1414ce740` |
| `BSShaderAccumulator::FinishAccumulatingScreenSplatter` (renamed in SE) | 99956 / `0x1412cca30` | 106601 / `0x1414b4b00` |

SE vtable `0x14185eea8`; slots 4 and 5 are the base (empty) SetupMaterial and RestoreMaterial. The AE renames did not take.

**Techniques.** Pass `0x5C006073` is the flare (descriptor 1, CS's `FLARE`), `0x5C006074` the splatter (descriptor 0, `SPLATTER`).
SetupTechnique: the splatter blends with mode 4 (DEST_COLOR, ZERO: the blood multiplies the frame); the flare with mode 5 (ONE, ONE)
and binds t3 = the HDR source (`DAT_143028f00[DAT_143232d58]`, a render target's SRV, or the default texture `DAT_14302c900`), CLAMP,
LINEAR. Both set depth mode 0 (no test, no write) and no stencil.

**SetupGeometry** maps VS and PS b2: `WorldViewProj` (c0-c3, the geometry's world times the camera's view-projection, transposed),
`LightLoc` (c4, `DAT_143232d60`), `Ctrl` (c5, `fBloodSplatterFlareOffsetScale` `DAT_143232d54`); PS `Alpha` (c0, the property's alpha
times its fade times `DAT_141e0e374`, and for the flare `DAT_141e0e370 * DAT_143232d50`). Textures: the splatter's t0 (colour,
property +0x88) and t1 (alpha, +0x90), CLAMP, LINEAR; the flare's t2 (+0x98).

**The draw.** `Main::Draw` (35560 `+0xA6A` / 36559 `+0xA73`) calls `Main::RenderScreenSplatter` after
`ImageSpaceManager::RenderWorldPostProcess` (the tonemap and the rest of the ImageSpace chain), when the ScreenSplatter singleton's
node has children. It sets the camera data to ScreenSplatter's camera, RT0 = **kFRAMEBUFFER** (the back buffer), and calls
FinishAccumulatingScreenSplatter on the splatter accumulator (SE `DAT_143233420`), which is `RenderBatches(0x5C006073 .. 0x5C006074,
flags 0)` at **SE 99956 `+0x1D` / AE 106601 `+0x21`**, then the first-person view's end. The draws reach `DrawTriShape` (75477 / 77263).

## The family

Both graph modes draw the blood from game data (`BloodSplatterNative.cpp`); the engine's splatter cull and submit never run. The shared
pieces are `SceneRenderer/EngineAccess/Family` (render-graph.md, "Shared helpers for engine families"; programs and setup are in
[primary-path.md](./primary-path.md)).

- **The game half** runs RenderWorld's light flare setup on the game thread and copies its outputs and ScreenSplatter::Update's into
  `Snapshot::BlockId::ScreenBlood`.
- **The draws.** At Main::Draw's call of RenderScreenSplatter CS walks ScreenSplatter's root and makes the draws the engine would. The
  flare's t3 is the adapted luminance, read as a published engine target.
- **The pass** (`BloodSplatterDraws.cpp`). The client (`cs.blood-splatter`) at the EngineDraws anchor draws them into the finished
  scene (`UiTargets::Targets::sceneTarget`: the back buffer, or HDR Display's scene texture while HDR is on)
  with `BloodSplatter.hlsl` built for ORG. The engine keeps at most `iBloodSplatterMaxCount` splatters (a game setting: 25 in
  Skyrim.esm), each a splatter and a flare draw. The client registers at setup, and a back buffer made again is
  its slot's next version, so the first hit does not rebuild a graph mid-fight.
- **Streamed textures.** The blood textures (`sBloodSplatterColor01OPTFilename`, `Alpha01`, `Flare01`) are streamed, and GpuTextures
  pins every view it imports at its full window. A draw whose texture has no full window yet is left out until it has.
