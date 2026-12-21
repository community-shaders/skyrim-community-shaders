# RaceMenu paint controls

Advanced Skin loads `Interface/CSPaint.swf` when the player opens RaceMenu on SE or AE with skee64 installed. The paint bridge stays disabled when PBRMakeup.dll is present. Other CS serialization handlers remain available.

Community Shaders owns the SKSE co-save ID **CSHD**. Advanced Skin uses **SPNT** version 1 with a six-byte payload per accepted override. Builds that used the prototype PMK1 ID do not transfer paint through game saves. To keep test settings, export a RaceMenu .jslot with the earlier build, disable the standalone plugin and import the preset with this build. The existing pbrMakeup.layers preset format is unchanged. Loading a preset without that key clears overrides.

Select **Reset Material** with the mouse or highlight it and press Left or Right. The two values show dashes while previewing the original material. Accept removes just the selected record. Cancel restores the previous settings. Moving a slider after reset starts a new override.

Accepting a tint queues a game-thread check of its type, relative index and absolute slot. A changed or missing mapping cancels the write, including a reset. A preset save requested before that check finishes reports an error and leaves the destination untouched. Geometry overlays commit immediately.

The bridge pins a read-only preset through both native load and paint decoding. When saving overrides, CharGen writes to a private sibling. The bridge verifies the combined JSON, checks the destination against the pre-save snapshot and publishes by atomic replacement or a non-overwriting move. An intervening rename leaves the displaced file in a sibling `.cs-*.bak`. If replacement and rollback both fail, keep the complete new `.cs-*.tmp` as well. A successful legacy `.slot` load or invalid paint after native load clears old overrides.

After SKSE plugin loading, a non-VR installation with skee64 and without PBRMakeup.dll sets `CS_SKIN_PAINT` to enable the extra constants and mask. When an older DLL compiles these shaders without that define, it uses the original skin path. The skin profile keeps its original offset at byte 32 in b7. The last 16 bytes hold the paint parameters. Only the skin pixel shader uses t59 for the tint mask. The compute shader runs when the inputs change. It keeps premultiplied values in RGBA16F to preserve low coverage through successive blends. At 2048² a single tint uses 32 MiB of targets and multiple tints use 64 MiB. Clearing tints or disabling skin releases those targets.

## Build and test

From the repository root, run `python tools/skin-paint/build.py path/to/ffdec.jar` with Java and JPEXS FFDec 18.5. The script creates a blank AS2 movie, then imports the supplied ActionScript. No input files from RaceMenu are needed.

Run `node tools/skin-paint/test-ui.cjs` to simulate picker navigation and CharGen events. To check the generated movie as well, export its scripts with FFDec and pass the exported frame 1 DoAction.as path as an additional argument.

Compile `test-layers.cpp` with MSVC, C++23, assertions enabled and the nlohmann/json include path. Run it with optional paths to existing .jslot files. The tests read those files and exercise the JSON codec in memory.

Compile test-records.cpp as a standalone test with MSVC, C++23, /DNOMINMAX, /Isrc and assertions enabled. It uses the production record codec and dispatcher with a simulated SKSE stream.

Compile test-publish.cpp together with src/Features/Skin/Paint/Presets.cpp using the same settings and /DNOMINMAX. It stages a disposable game directory under the Windows temp folder and tests shared read locks, concurrent creation and replacement, cancellation, size boundaries, numeric precision and round trips.

Run `python tools/skin-paint/test-lighting.py path/to/merged/Shaders --fxc path/to/fxc.exe` to check direct and indirect highlight blending, wetness continuity, scattering coverage, effective roughness, ambient occlusion and forward rendering without dynamic cubemaps.

## In-game checks

- Toggle Advanced Skin off and back on during a picker edit. Verify the pending values can still be changed and accepted.
- Open a picker before the tint list is ready. Leave it open and verify that both controls appear. Try a race change and check that an old draft cannot write to a different tint.
- After loading a save with tint overrides, verify recovery when a texture becomes available late. Compare wet highlights at the edge of a metallic tint, then check deferred Burley and Separable SSS. Check full metal in forward rendering without dynamic cubemaps.
- Open a visible warpaint tint and a body overlay. Change Roughness and Metallic independently, then check both Accept and Cancel.
- Check hands and feet with the skin exposed. Compare the player against an NPC wearing the same paint.
- Save and reload a game and a preset. Check that browsing the preset list leaves materials untouched.
- Check the unmodified lighting path with no overrides, with Advanced Skin disabled and with RaceMenu absent.
- Lock a disposable preset against replacement and verify that the game reports a failed save. Load an invalid paint extension and verify that the last appearance's paint is gone.
- Capture a player draw with window shadows enabled. Check PS t59 and t107 separately. Compare no paint, opaque paint and fractional coverage at the same camera and light count. Clear all tints and verify that the mask targets are released.
