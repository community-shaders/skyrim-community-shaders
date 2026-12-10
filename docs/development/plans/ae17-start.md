# ae17-start: AE 1.7.104 stopped at the first load

Lead ae17, 2026-12-10, base 7691967426 (feat/render-camera), branch fix/ae17-start.

## Cause

`DCLF::Features::BloodSplatter::Address::kFlarePoint` named only the AE id 106384 (the flare point function, called by the
flare setup 106979 at +0x64). 106384 is not in the 1.7.104 Address Library, and `Engine::Offset` falls back to the AE id on
1.7.104 when no `ae17` id is given. The first world frame's blood capture (`BloodSplatterNative.cpp`, the game thread after
the load) resolved it, CommonLib logged `Failed to find the id within the address library: 106384` and `report_and_fail`
stopped the game: a message box and exit for the user, a 15 s render hang at the loading screen in the lab. The id came in
with 9e14b75c53 (fix(dclf): aim the blood flare at the drawn view, 2026-12-09). The last good 1.7.104 run before it was the
rm17 runs of 2026-12-06 (d19b435cf).

## Fix

`kFlarePoint{ { 106384 }, { 99740 }, { 527758 } }`. On 1.7.104 the flare setup (same id 106979) calls 527758 at +0x73 with the
same arguments (rcx the ShadowSceneNode, rdx eye, r8 forward, r9 the out point; 1.7.104 zeroes the out point before the call).
The two bodies, compared by normalized disassembly, differ only in register choice and an inlined TLS read; the ShadowSceneNode
fields read are the same.

## Checks

- Every `Engine::Offset` / brace id table in `src` and SceneWriterFramework (403 entries), every `RelocationID`/`VariantID` pair
  and `REL::ID` in `src`, SWF and CommonLib's non-vtable ids: kFlarePoint was the only AE id missing from the 1.7.104 library
  without a 1.7.104 id (the SWF hits are per-runtime tables, not misses). Script: an extension of rt17104's `xmap.py`.
- The hook sites added since 2026-12-06 (Camera Latency Fix's poll-controls tail jump +0x23 and mouse poll read +0x74,
  RenderThread's DrawInterface call +0x371, the lane's entry batch end +0xAB, Testing's +0x7B) map to the same offsets on 1.7.104.

## Lab setup for 1.7.104 (already on disk, no cs-test change needed)

- Game: `D:\Skyrim installations\1.7.104` (1.7.104 SkyrimSE.exe sha256 846EFCCF..., SKSE 2.3 `skse64_1_7_104.dll` and loader,
  1.7.104 Shaders.bsa, all matching SkyrimVersionSwitcher's catalog). MO2 instance `C:\Modding\MO2 1.7.104` (gamePath set to
  it, Address Library with versionlib-1-7-104-0.bin). Lab `D:\CSLab-AE17`. The user's Steam install and main MO2 were not touched.
- Run with `CS_TEST_MO2="C:\Modding\MO2 1.7.104" CS_TEST_LAB=D:\CSLab-AE17` (the README's SE pattern) and
  `--set game.save=Save67_00000000_0_507269736F6E6572_Tamriel_000000_20261104153530_1_1`: the newest save in Documents (Save104,
  the user's full modlist) stops at the main menu on the small 1.7.104 modlist (the missing-content prompt), so the save must be named.
- The stage `ae17-17` (in the 1.7.104 instance) had its shared cache seeded by copying `D:\CSLab\ShaderCaches\m490` (11 GB on D:);
  the inherited rm17 cache was 4 days old and the first run timed out compiling.

## Evidence

- Before: `1210-125300-ae17-17-native-vulkan-quick-ae17-repro3`: menu, load, then `[C] Failed to find the id within the address
  library: 106384` right after `face tint bake 1 queued` on the first world frame, then the hang watchdog.
- After, 1.7.104: `1210-125630-ae17-17-native-vulkan-quick-ae17-fix` passed (world at 51.7 s, Whiterun road shot looks right,
  no critical line); `1210-125737-ae17-17-d3d11-quick-ae17-fix` passed (same view; the frame and HUD are uniformly at ~25% of
  native's brightness: the load fade-in, the shot is 60 frames after a 7 s load).
- AE 1.6.1170 (default lab, stage `ae17`): `1210-125843-ae17-native-vulkan-quick-ae17-ae` reached the world, no critical line,
  the shot looks right; "failed" on the 4K-vs-1080p reference size only. SE: compile only (one binary for every runtime; the
  change is a constant).

## Left

- No reference shots for 1.7.104 (`MO2 1.7.104:` keys); not accepted.
- An id audit like the one above is not in CI: a new AE-only id in an `Engine::Offset` without a 1.7.104 counterpart fails the
  same way. A build-time or test-time audit against the three libraries would catch it.
