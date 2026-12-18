# RaceMenu paint controls

Advanced Skin loads `Interface/CSPaint.swf` when the player opens RaceMenu on SE or AE with skee64 installed. Disable the standalone PBR Makeup plugin before testing. Both implementations use the same SKSE serialization ID. A RaceMenu preset stores accepted per-slot settings in `pbrMakeup.layers`. Loading a preset without that key clears overrides.

## Build and test

From the repository root, run `python tools/skin-paint/build.py path/to/ffdec.jar` with Java and JPEXS FFDec 18.5. The script creates a blank AS2 movie, then imports the supplied ActionScript. No input files from RaceMenu are needed.

Run `node tools/skin-paint/test-ui.cjs` to simulate picker navigation and CharGen events. To check the generated movie as well, export its scripts with FFDec and pass the exported frame 1 DoAction.as path as an additional argument.

Compile `test-layers.cpp` with MSVC, C++23, assertions enabled and the nlohmann/json include path. Run it with optional paths to existing .jslot files. The tests read those files and exercise the JSON codec in memory.

## In-game checks

- Open a visible warpaint tint and a body overlay. Change Roughness and Metallic independently, then check both Accept and Cancel.
- Check hands and feet with the skin exposed. Compare the player against an NPC wearing the same paint.
- Save and reload a game and a preset. Check that browsing the preset list leaves materials untouched.
- Check the unmodified lighting path with no overrides, with Advanced Skin disabled and with RaceMenu absent.
