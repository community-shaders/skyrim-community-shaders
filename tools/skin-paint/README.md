# RaceMenu paint controls

Advanced Skin loads `Interface/CSPaint.swf` when the player opens RaceMenu on SE or AE with skee64 installed. Disable the standalone PBR Makeup plugin before testing. Both implementations use the same SKSE serialization ID. A RaceMenu preset stores accepted per-slot settings in `pbrMakeup.layers`. Loading a preset without that key clears overrides.

The bridge stages and verifies JSON in the preset directory. It checks the original bytes with write sharing disabled and uses `ReplaceFileW` to publish. If a competing rename displaces different bytes, the bridge keeps that file as a sibling `.cs-*.bak` and reports a recovery warning. If CharGen loads an appearance but its paint cannot be decoded, the previous overrides are cleared. A successful legacy `.slot` load also clears paint.

The DLL sets `CS_SKIN_PAINT` to enable the extra constants and mask. When an older DLL compiles these shaders without that define, it uses the original skin path. The skin profile keeps its original offset at byte 32 in b7. The last 16 bytes hold the paint parameters. Only the skin pixel shader uses t59 for the tint mask. The compute shader runs when the inputs change. It keeps premultiplied values in RGBA16F to preserve low coverage through successive blends. At 2048² a single tint uses 32 MiB of targets and multiple tints use 64 MiB. Clearing tints or disabling skin releases those targets.

## Build and test

From the repository root, run `python tools/skin-paint/build.py path/to/ffdec.jar` with Java and JPEXS FFDec 18.5. The script creates a blank AS2 movie, then imports the supplied ActionScript. No input files from RaceMenu are needed.

Run `node tools/skin-paint/test-ui.cjs` to simulate picker navigation and CharGen events. To check the generated movie as well, export its scripts with FFDec and pass the exported frame 1 DoAction.as path as an additional argument.

Compile `test-layers.cpp` with MSVC, C++23, assertions enabled and the nlohmann/json include path. Run it with optional paths to existing .jslot files. The tests read those files and exercise the JSON codec in memory.

Compile test-publish.cpp together with src/Features/Skin/Paint/Presets.cpp using the same settings and /DNOMINMAX. It stages a disposable game directory under the Windows temp folder and tests a destination locked against replacement, cleanup, numeric precision and a successful round trip.

Run `python tools/skin-paint/test-lighting.py path/to/merged/Shaders --fxc path/to/fxc.exe` to check direct and indirect highlight blending, ambient occlusion and forward rendering without dynamic cubemaps.

## In-game checks

- Toggle Advanced Skin off and back on during a picker edit. Verify the pending values can still be changed and accepted.
- Open a visible warpaint tint and a body overlay. Change Roughness and Metallic independently, then check both Accept and Cancel.
- Check hands and feet with the skin exposed. Compare the player against an NPC wearing the same paint.
- Save and reload a game and a preset. Check that browsing the preset list leaves materials untouched.
- Check the unmodified lighting path with no overrides, with Advanced Skin disabled and with RaceMenu absent.
- Lock a disposable preset against replacement and verify that the game reports a partial save. Load an invalid paint extension and verify that the last appearance's paint is gone.
- Capture a player draw with window shadows enabled. Check PS t59 and t107 separately. Compare no paint, opaque paint and fractional coverage at the same camera and light count. Clear all tints and verify that the mask targets are released.
