# senative: SE 1.5.97 native parity

Branch `fix/se-native` from org_integration ee8ec4bf6. /O2 (`build\Opt`), stage `senative`.

## State

Analysis, fixes and AE checks are done. The SE runs (step 1 reproduction, step 4 parity) were not started: the SE lab was
held for main's val8 batch, and the run ended before "SE lab free". The SE profile's plugins.txt was never touched.

## Failures on record (every SE run in C:\Modding\CS-AB\runs, 11-25 to 12-01)

| Failure | Runs | Cause | State |
|---|---|---|---|
| t98 tap error read as a hang | 1129-0725xx (3) | mirror ordering (rel-sedclf, decision 288) | fixed |
| "Binding replacement requires a structural alias edit" | 1129-203232 | two epochs' alias plans (alias-fatal, decision 299) | fixed |
| "the previous shot was not saved after 60 s" | 1129-202635, 1130-054248, 1130-101622 | below | fixed here, to confirm on SE |
| AE shot reference fails | 1130-052336, -072440, -135713 | SE save against AE refs; run SE with `expect.shot_refs=[]` | expected |
| compile timeouts | 1130-045643, -050148 | cold SE shader cache (own d3dcompiler) | warm-up run |

No SE address, offset or layout was involved in any of them; Ghidra was not needed.

## Cause of the lost shots

1. **The cloud map step set churned** (general, not SE). `ORGCloudInputs::Gather` flags a twin each frame until a
   registration holds it (`s_twinsChanged`), and `ORGCloudMaps::EndFrame` observed a new `StepSetKey` each time, a new pointer
   with the same steps and twins. Each new value restaged the pending frame revision, and the registration (`makeClient`, which
   fills `s_registeredTwins`) only runs once a revision starts, so the loop fed itself. SE's save: 84 step sets, revision 8
   adopted 383 frames after its first input, "staged builds 9" (1130-101622); 280 step sets in 1201-062310 (SE guest). AE hits it
   too: 1201-070537 guest vram-loads (10 sets, 318 frames), 1201-081348 membranes (189 sets, 211 frames).
2. **The shot's copy waits for that revision.** "Screenshot: capture 1 waits for a run that holds its copy", then "was not read
   back after 600 capture points; it is lost" (older builds; 9b0aa8286 since added a 30 s floor).
3. **A lost capture never released the scripted count**, so the step waited its full 60 s and blamed the shot.
4. **SE runs open CS's first-start dialog** (slot SettingsUser.json has `FirstTimeSetupCompleted` false; AE's MO2 overwrite has
   true): csMenu true in every SE run (FGTEST lines), the game paused behind the menu, and shots show the dialog.
   1129-202635's revision 8 took 545 frames with the menu up.

## Changes

- `5090bbdeb fix(physical-sky)`: EndFrame skips a set equal to the one last observed (same step pointers, same twin set).
- `f177d17c9 fix(screenshot)`: ORGScreenshot calls OnPixels with no data when it gives a capture up (lost or unmappable);
  ScreenshotFeature logs `[TEST] shot X was lost` and releases the scripted count. Bursts keep their own give-up.
- `85b653c43 test(cs-test)`: base.toml saved settings set `Menu.FirstTimeSetupCompleted = true`.

## Runs (AE 1.6.1170, stage senative)

| Config | Run | Result |
|---|---|---|
| guest+vram-loads | 1201-110206-senative-guest-vram-loads-sn1 | passed; 2 step sets (base 1201-070537: 10), longest revision 22 frames (base 318) |
| native-vulkan, native-d3d12, guest, d3d11 quick | 1201-1106xx..1121xx `sn-ae` | all passed against references |

Changed .cpp files build as standalone objects (not in unity batches).

## Left

- SE native-vulkan and native-d3d12 quick x5 each, SE native stall-walk, a main-menu load: not run. Recipe in the task: SE MO2,
  `CS_TEST_LAB=D:\CSLab-SE`, stage from `CS AB p3-se` + DXVK/Streamline DLLs + features/*/SKSE, `game.save=SETest`,
  `game.mods_off=["TressFXSSE"]`, `expect.shot_refs=[]`, `*TerrainHelper.esp` in plugins.txt for the runs. Native D3D12 on SE
  has never been run.
- `s_registeredTwins` is written in `makeClient` and read by Gather; if the client is made off the render thread this is a race.
  Not checked.

## Proposed decision line

**senative: SE native's lost shots were a cloud map revision loop** ([senative.md](senative.md)). Physical Sky's cloud maps
observed an equal step set every frame until a registration held a new twin, which restaged the pending frame revision for
hundreds of frames (SE's save and AE vram-loads/membranes); the screenshot copy waiting on it was lost and the step waited 60 s.
An equal set is no longer observed (AE vram-loads 10 -> 2 sets, 318 -> 22 frames), a lost graph capture releases the scripted
shot, and cs-test closes CS's first-start dialog (open in every SE run). SE parity runs pending.
