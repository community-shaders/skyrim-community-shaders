# RaceMenu paint controls

Advanced Skin loads `Interface/CSPaint.swf` when the player opens RaceMenu on SE or AE with skee64 installed. The paint bridge stays disabled when PBRMakeup.dll is present. Other CS serialization handlers remain available.

Community Shaders owns the SKSE co-save ID **CSHD**. Advanced Skin writes **SPNT** v1 (six bytes) for geometry overlays and unbound legacy tints. Bound tints use **SPNT** v2 (16 bytes). RaceMenu presets retain the pbrMakeup.layers object. A preset containing a bound tint uses extension version 2 and names the type, normalized texture identifier, zero-based occurrence and group size. The identity excludes color and opacity. No runtime addresses are serialized.

An accepted tint follows its type and texture through slot reordering. A missing match stays inactive until a compatible layer is present. Identical textures on the same type use live object identity during a reorder and occurrence order after a reload. After all objects have been rebuilt there is no way to distinguish otherwise identical entries beyond their order. Switching to a different texture may therefore show its own material settings.

When a duplicate group keeps its size but only some masks survive, surviving masks take priority. If a new mask takes a moving mask's old slot, it does not inherit the displaced mask's material. The game provides no persistent identity for the recreated masks. A race or sex change invalidates live object identities and pending tint edits. Saved materials still match by type, texture and occurrence.

Version 1 presets and CSHD saves with only absolute tint slots are read and bound against the first available player list. They cannot recover a previous order that was already lost. Keep a copy before upgrading. Older builds do not understand the new tint records or version 2 presets. To transfer PMK1 prototype settings, first export a RaceMenu .jslot with the older build, disable the standalone plugin and import the preset here. Loading a preset without the paint key clears overrides.

Select **Reset Material** with the mouse or highlight it and press Left or Right. The two values show dashes while previewing the original material. Accept removes just the selected record. Cancel restores the previous settings. Moving a slider after reset starts a new override.

The picker checks the entry, type and slot again before accepting an edit. A reused or replaced entry with a different target cancels the draft. Reopen the color picker to edit the new layer. Accepting a tint also queues a game-thread check of its race, sex, type, relative index, absolute slot, live object and available texture identity. A changed or missing mapping cancels the write, including a reset. A discarded tint edit reports a conflict whether the collector or the final confirmation detects the change first. A preset save requested before that check finishes reports an error and leaves the destination untouched. Geometry overlays commit immediately.

Closing and reopening RaceMenu clears unaccepted previews. Loading another preset or game invalidates the pending edit. If SKSE's save message arrives on the same thread as the player tint collector, it confirms any pending edit or reset before serialization. The queued task then has nothing left to apply. If serialization itself runs on that thread first, it validates a copy for this save.

The save message and the record callback have no assumed thread affinity. If both arrive off the collector thread while validation is still pending, the writer logs a warning and saves only confirmed materials. The pending change remains queued in the live session. Save again once validation has finished to include it. No worker reads player objects or waits for a game task.

The bridge pins a preset through native load and paint decoding. CharGen's load result and output data are preserved. A successful legacy `.slot` load or invalid paint after a successful native load clears old overrides. Invalid paint also triggers a separate warning.

When saving overrides, CharGen writes to a private sibling. The bridge verifies the combined file and checks the original's file identity and contents under a lock that prevents writes and renames. It uses the existing file handle to locate the backing name when a virtual filesystem redirects the open. Staging and destination must be on the same volume. CharGen still handles saves without overrides directly.

For an existing preset, the bridge uses a Windows file transaction when available. Both renames stay private until commit. A conflict or commit failure aborts the save. Readers with incompatible sharing modes can block a save. Transaction support is optional and resolved at runtime.

If transaction support is unavailable, the bridge moves the verified original to a backup, then moves the new file into the vacant name. Only this fallback has a short interval when the path can be absent. Neither publication nor rollback overwrites a competing file. If the second move fails, check the sibling `.cs-*.tmp` for the new save. If rollback is blocked or the process stops between moves, also check `.cs-*.bak` for the original before retrying.

After SKSE plugin loading, a non-VR installation with skee64 and without PBRMakeup.dll sets `CS_SKIN_PAINT` to enable the extra constants and mask. When an older DLL compiles these shaders without that define, it uses the original skin path. The skin profile keeps its original offset at byte 32 in b7. The last 16 bytes hold the paint parameters. Only the skin pixel shader uses t59 for the tint mask. The compute shader runs when the inputs change. It keeps premultiplied values in RGBA16F to preserve low coverage through successive blends. At 2048² a single tint uses 32 MiB of targets and multiple tints use 64 MiB. Clearing tints or disabling skin releases those targets.

## Build and test

From the repository root, run `python tools/skin-paint/build.py path/to/ffdec.jar` with Java and JPEXS FFDec 18.5. The script creates a blank AS2 movie, then imports the supplied ActionScript. No input files from RaceMenu are needed.

Run `node tools/skin-paint/test-ui.cjs` to simulate picker navigation and CharGen events. To check the generated movie as well, export its scripts with FFDec and pass the exported frame 1 DoAction.as path as an additional argument.

Compile `test-layers.cpp` with MSVC, C++23, assertions enabled and the nlohmann/json include path. Run it with optional paths to existing .jslot files. The tests read those files and exercise the JSON codec in memory.

Compile `test-records.cpp` as a standalone test with MSVC, C++23, /DNOMINMAX, /Isrc and assertions enabled. It uses the production record codec and dispatcher with a simulated SKSE stream. It checks save messages and record callbacks on the collector and worker threads, including resets and target changes.

Compile `test-publish.cpp` as a standalone translation unit with the same settings. It uses real Windows file operations in a disposable game directory under the Windows temp folder. Use a temp volume advertising `FILE_SUPPORTS_TRANSACTIONS` for the concurrent reader and commit failure cases. The test also forces the portable path and injects conflicting writers before backup, publication and rollback.

Run `python tools/skin-paint/test-lighting.py path/to/merged/Shaders --fxc path/to/fxc.exe` to check direct and indirect highlight blending, wetness continuity, scattering coverage, effective roughness, ambient occlusion and forward rendering without dynamic cubemaps.

## In-game checks

- Toggle Advanced Skin off and back on during a picker edit. Verify the pending values can still be changed and accepted.
- Open a picker before the tint list is ready. Leave it open and verify that both controls appear. Try a race change and check that an old draft cannot write to a different tint.
- After loading a save with tint overrides, verify recovery when a texture becomes available late. Compare wet highlights at the edge of a metallic tint, then check deferred Burley and Separable SSS. Check full metal in forward rendering without dynamic cubemaps.
- Open a visible warpaint tint and a body overlay. Change Roughness and Metallic independently, then check both Accept and Cancel.
- Swap two tints of one type during preview and reset. Check for one warning and no unintended writes. Try different textures and two occurrences of the same texture. Export and reload the preset, then check a race change and restoration.
- Check hands and feet with the skin exposed. Compare the player against an NPC wearing the same paint.
- Save immediately after accepting a tint change or reset and check the material after reloading. Save and reload a preset. Check that browsing the preset list leaves materials untouched.
- Check the unmodified lighting path with no overrides, with Advanced Skin disabled and with RaceMenu absent.
- Lock a disposable preset against replacement and verify that the game reports a failed save. Load an invalid paint extension and verify that the appearance still loads, a warning appears and the previous paint is gone.
- Capture a player draw with window shadows enabled. Check PS t59 and t107 separately. Compare no paint, opaque paint and fractional coverage at the same camera and light count. Clear all tints and verify that the mask targets are released.
