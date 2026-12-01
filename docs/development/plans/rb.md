# R-B: small shading correctness items (2026-12-01)

Lead `rb`, branch `fix/rb-shading` from org_integration f060599af. Items from FOLLOWUPS L36, L51, L65, L79, L99-100, L160,
L194-198, L218-223 (`D:\Dev\engine-re`). Survey corrections are on `re/rb` in `D:\Dev\engine-re-rb` (a81598b).

Each item was checked in the AE binary (Ghidra, 1.6.1170) and, where it mattered, on SE.

## 1. Shadow-filter selector 3

What the engine sends: `BSUtilityShader::GetPixelDescriptor` (AE `0x141522260`) puts bits 0, 1 and 2 of the byte at AE
`0x142032ffc` (SE 513193) into descriptor bits 17, 18 and 19. The byte is an image constant 3 with no writer, so every
shadow-mask descriptor carries bits 17 and 18.

What 3 means: before 1.7.99 the field is 3 bits wide, and 3 is the PCF filter. CS's Utility.hlsl used `SHADOWFILTER == 3` for
PCF until #2674 (e6a6d82de, 1.7.99 support) moved it to the 1.7.99 one-hot field (1, 2, 4, 8). The same PR added
`NormalizeLegacyUtilityDescriptor`, which rewrites 3 to 4 (PCF) and 5-7 to 0 on legacy runtimes. The shader hooks apply it
(`Hooks.cpp` `NormalizeLegacyUtilityDescriptors`, also on `modifiedPixelDescriptor`), and so does the native shadow mask
(`ShadowMaskNative.cpp:456`, since 14c438636).

Evidence that it is handled: "Unsupported Utility shadow-filter selector" appears in 18 of 12,545 run logs in
`C:\Modding\CS-AB\runs`, all from 2026-11-11 (`p35-shadow-mask-org1*`, `p35-p5-all-census-misc*`), the retired p35 shadow-mask
port. None since.

Change: `GetUtilityShaderDefines` applies the same rewrite on legacy runtimes, so a caller that passes the engine's descriptor
as it is gets PCF too, not the error path. The rewrite is idempotent, so the hooks' descriptors are unchanged. No shot change.

## 2. `iNumFocusShadow`

The write in `BSShaderRenderTargets_Create` set the INI Setting `iNumFocusShadow:Display` to 0. The Setting's value (AE
`0x142035808`) has two readers, both CRT initializers that run before WinMain (AE `0x1400fd770`, `0x1400fd790`). They copy it
to `0x14332a47c` (read by the focus shadow loop, AE `0x140647a20`) and `0x14332a480` (read by
`BSShaderManager::InitializeResources`). The write has done nothing since it was added (0f79d567a, volumetric shadows, with a
VR address; VR support was later removed), and focus shadows have rendered all along. The ORG ports implement them
(`ShadowMaskNative` `drawFocusShadows`).

Change: removed the write. Turning focus shadows off for real (writing the two copies) would change shadows on the player and
nearby actors in every mode; that is the user's call if wanted.

## 3. TruePBR grass early-Z

Vanilla grass `SetupTechnique` sets the AlphaTest bit from the byte at AE `0x14328cc79` = State + 0x59 (State at
`0x14328cc20`), and SE `0x14302c8e5` = State + 0x55. CommonLib's `useEarlyZ` is +0x55 on both, which on AE is the letterbox
byte. Change: `TruePBR.cpp` reads State + `REL::Relocate(0x55, 0x59)`.

Visible effect: early-Z is off in gameplay and letterbox is normally 0, so both read false in the world. They differ only in
the loading screen and menu scenes, which draw no TruePBR grass in the lab's scenes. No shot change expected.

## 4. TruePBR land shadows

Kept as is. PBR land has always cast shadows:

- The first version (f54b482ff, 2024-08) did `static const bool bDrawLandShadows = settings->GetSetting("bDrawLandShadows:Display")`.
  `GetSetting` returns a `Setting*`, so the bool was true whenever the setting existed.
- #912 (4bb67dd2e, 2025-01) replaced it with `true`, and in the same hunk changed `bEnableLandFade` to `GetBool()`. So the author
  fixed the sibling read and kept shadows on.

Vanilla land follows `bDrawLandShadows` (default 0; AE `TESObjectLAND::SetupMaterial` is its only reader). Making PBR land
follow it would remove land self-shadowing that PBR users have always had. The evidence points to intended, or at least
long-established, behaviour.

## 5. Land tangent encoding

The engine: `TESObjectLAND::CreateQuadGeometry` (AE `0x1402af3a0`) stores the tangent's x at vertex +0x0C as
`(t.x + 1) * [0x141ad285c]`, and that constant is 0.5. t.y and t.z go into bytes +0x17 and +0x1B as `(v + 1) * 127.5`.

Vanilla: the MTLand VS in `Skyrim - Shaders.bsa` (`shadersfx/shaders011.fxp`, Lighting VS id 0x8000001) reads it raw
(`mov o3.x, v0.w`, `mov r4.x, v0.w`) and decodes the bytes with `* 2 - 1`. CS's Lighting.hlsl copied that. So the tangent's x
is `(t.x + 1) / 2` in vanilla and CS: right on flat ground (t.x = 1), about 5 degrees off at a 45 degree slope and 11 degrees at
60.

Change: the LANDSCAPE VS decodes `Position.w * 2 - 1`. Other meshes store a plain float there and are unchanged. This makes
land normal maps and parallax follow the slope correctly; it is a small departure from vanilla's look on steep land.

## 6. LLF attach gate

Confirmed in the binary. The gated call is `ShadowSceneNode::UpdateLight` (AE `0x1414a2530`), reached each frame only for lights
with `dynamic` (+0x46) and `pointLight` (+0x44). It passes "visible only" = `dynamic` and node == `shadowSceneNode[0]`, and
`BSLight::AttachSubtree` (AE `0x141509520`) then takes a receiver only with bit 26 (`kAccumulated`) or bit 11 (`kAlwaysDraw`) of
`+0xF4`. So every walk the gate skips depends on last frame's visible set, and on receivers' bounds (objects moving into a still
light's radius are stale the same way).

Left as is: no shading reads those lists in the world while LLF is loaded (the gate runs only then). Lighting's pass light loop
is compiled out under `LIGHT_LIMIT_FIX` and `NumStrictLights` is 0 in the world; Effect.hlsl and Water.hlsl read no pass point
lights; the menu scene (where LLF does read pass lights) is never gated. Covering the receivers would mean walking them, which is
the cost the gate removes. Change: the signature's comment says this.

## Validation

- Build: `tools/lab-build.cmd` into `build\Opt` (fresh configure), linked clean.
- Shader: FXC `vs_5_0 /O3` of Lighting.hlsl with `VSHADER LANDSCAPE VC` gives `mad r2.x, v0.w, 2, -1`; without LANDSCAPE it
  is still `mov r2.x, v0.w`.

## Runs

Stage `rb` (b9c0612e0, Opt), `CS_TEST_BACKGROUND=1`, all passed. Stage deleted afterwards.

| Run | Result |
|---|---|
| `1201-081308-rb-d3d11-quick-rb-warm` | passed; same as org_integration's `1201-080350-dir3-d3d11-quick-q-d3d11` (mean diff 3.7, 0.003% over 32) |
| `1201-081434-rb-guest-quick-rb1` | passed; matches the dir3 guest shot apart from the guard's pose |
| `1201-081649-rb-native-vulkan-quick-rb1` | passed |
| `1201-081539-rb-native-d3d12-quick-rb1` | passed; matches the dir3 native-d3d12 shot apart from the guard's pose |
| `1201-081803-rb-d3d11-rb-slope-rbs1` / `1201-081926-dir3-d3d11-rb-slope-rbs-base` | an ad-hoc config (coc Riverwood, time stopped at 13:00, AI off, headings 0/90/270; not committed). The diffs (mean 10-11) are spread over foliage, shadows and the actor, like run-to-run noise; the land change is not separable in these views |

The quick d3d11 shot is dark (eye adaptation 60 frames in), the same in the org_integration baseline, so mode-vs-d3d11 diffs of
that shot are large in both builds. The tangent fix stands on the engine code and the vanilla bytecode, not on a shot.
No crash or hang. One `native-vulkan+quick` launch failed in the harness itself (`PermissionError` on `lab\slot-1.lock` when
three runs started at once); the rerun passed.

## Decisions

- Proposed decision-log line: "R-B (2026-12-01): legacy shadow filter 3 is PCF and maps to 4 everywhere; the no-op
  iNumFocusShadow write is gone and focus shadows stay on; TruePBR grass reads early-Z at SE/AE +0x55/+0x59; PBR land keeps
  casting shadows (established behaviour); land tangent x is decoded (`* 2 - 1`), fixing a vanilla bug; LLF's attach gate keeps
  stale receiver lists because no world shading reads them."
