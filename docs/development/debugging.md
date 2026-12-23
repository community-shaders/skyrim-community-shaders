# Debugging and testing in game

Where to start when something looks wrong, is slow, or crashes, and how to prove a fix. This page picks the tool and gives the
first command. The linked pages hold the details.

Most of the work goes through **cs-test** ([tools/cs-test/README.md](../../tools/cs-test/README.md)). It starts the game from a
private copy (a lab slot), loads a save, runs scripted steps, and reports one definite outcome. It never changes the installed
game, Mod Organizer 2's profile or your saves. Prefer it to starting the game by hand: a run can be repeated exactly, compared
with another, and left alone.

The test steps, FlickerScope and the render graph's commands are not in Release builds. Use `Dev-Fast` or another non-Release build.

## The workflow

1. **Say what is wrong in one sentence**, with the place, the mode and the graphics card.
2. **Look whether it is known:** [dclf-open-defects.md](./dclf-open-defects.md) and [known-mod-issues.md](./known-mod-issues.md).
3. **Reproduce it in the smallest run** that shows it: an existing config if one fits (`tools/cs-test/configs/`, each file's first
   lines say what it is for), else a new one that loads, goes to the place, does one thing and exits.
4. **Find out which modes show it** (next section). That alone often names the half of the code at fault.
5. **Measure it** with the tool for that kind of problem ([Pick the tool](#pick-the-tool)), so "better" is a number.
6. **Change one thing at a time.** Use switches and toggles first, then code.
7. **Show that the fix works:** the same run that failed now passes, and `quick` passes in the modes the change touches.
   Look at the pictures yourself. "Passed" only means that nothing the run checks went wrong.

Before each run, know what its result will tell you that you don't know yet. One mode is enough when the code is the same in all
of them.

## The modes, and what a difference means

Put a mode before any config with `+`: `native-vulkan+quick`.

| Mode | What runs | Use it as |
|---|---|---|
| `d3d11` | The engine renders, the render graph is off | The reference for how the picture should look |
| `guest` | The render graph on DXVK's Vulkan device | One thread renders and simulates, so cross-thread races rarely show |
| `native-vulkan` | The render graph alone, on its own render thread | The main native mode |
| `native-d3d12` | The same on D3D12 | Tells a Vulkan or driver fault from one of ours |
| `native-vulkan-lockstep`, `native-d3d12-lockstep` | Native with "Multithreaded engine" off: no render thread; input, update and render in order on the main thread | The compatibility mode; tells a threading fault from a port's |

- Wrong in `guest` and native, right in `d3d11`: a render graph port.
- Wrong in native only: threading, snapshots, or something the engine still does in `guest`.
- Wrong in native, right in lockstep: the render thread, the simulation lane, presentation interpolation, or a race between the game
  and render threads.
- Wrong in one native mode only: the backend (BasicRHI), a shader's compile for that API, or the driver.
- Wrong in `d3d11` too: a feature, the engine or another mod. Switch features off first, then start the game by hand without Community
  Shaders (`--set build.cs_off=true` only checks that the game loads: it runs no steps and takes no pictures).

## Set up cs-test once

You need Windows, Mod Organizer 2 with a working SKSE setup, Python 3.13, Visual Studio with `VCPKG_ROOT` set (as for building
Community Shaders), and Steam running. The slots hard-link the game's files, so the lab folder must be on the game's drive. It
needs room for a copy of the profile's enabled mods.

1. **Say where things are.** The defaults are those of one development machine. Set these as environment variables:

   | Variable | Meaning | Default |
   |---|---|---|
   | `CS_TEST_MO2` | Mod Organizer 2's instance folder | `C:\Modding\MO2` |
   | `CS_TEST_PROFILE` | its profile | `Default` |
   | `CS_TEST_ROOT` | runs, stages and locks | `C:\Modding\CS-AB` |
   | `CS_TEST_LAB` | the slots, on the game's drive | `D:\CSLab` |
   | `CS_TEST_REFS` | your own list of reference pictures, such as `C:\CSTest\refs.json` | the repository's `refs.json` |

   Set `CS_TEST_REFS` in any case. The repository's list names pictures that exist only on the machine that made it, so a run
   checked against it fails.

2. **Build the lab helper:** `tools\cs-test\lab\plugin\build.cmd`. It names Visual Studio 2026 as the generator: change it
   there if you have another version.
3. **Build Community Shaders and stage it.** The first stage of a name needs a full AIO folder for the files a DLL build lacks.
   A `BuildDev.bat` build has one. After that the worktree is enough:

   ```
   python tools/cs-test/cs_test.py stage <worktree>\build\ALL\aio --name mine
   python tools/cs-test/cs_test.py stage <worktree> --name mine          # later, from build\Dev-Fast
   ```

4. **Name a save of your own.** The configs load one particular save that is not in the repository. Give the name of one of
   yours, without `.ess`, on every run. Configs with fixed coordinates expect a save in Skyrim's main world.
5. **Make the first run:**

   ```
   python tools/cs-test/cs_test.py run native-vulkan+quick --stage mine --set game.save=MySave
   ```

   When it passes and its picture looks right, `cs_test.py ref accept <run folder>` makes that picture your reference. Later runs
   are checked against it.

The first run copies the mods and compiles shaders, so it takes much longer than later ones. `run <config> --dry-run` prints
what a run would do and starts nothing.

## Running and reading a run

```
python tools/cs-test/cs_test.py run native-vulkan+quick --stage mine --label before
python tools/cs-test/cs_test.py status
python tools/cs-test/cs_test.py compare <run A> <run B>
```

`--set` changes any key or switch for one run: `--set dclf.cull=frustum`, `--set env.CS_DCLF_STATS=1`. An unknown name is an error
before the game starts. Read a run folder in this order:

1. `result.json`: the outcome, the reason, and each check's result ([what the outcomes mean](./testing.md#outcomes)).
2. `shots/` and `bursts/`: the pictures.
3. `CommunityShaders.log`: the first error, not the last. Later ones are often its consequences.
4. `resolved.json`: the settings the run really had.

## Pick the tool

| You see | Start with |
|---|---|
| A wrong picture that stays | A `shot` step in two modes, then `shotdiff.py`; [Wrong pictures](#wrong-pictures) |
| Something flashes for a frame or two | [Flicker](#flicker) |
| Something is missing or wrongly placed in DCLF's drawing | `<mode>+dclf-parity` and a [diagnostic capture](./diagnostic-capture.md) |
| Wrong values on the GPU | [Looking at GPU data](#looking-at-gpu-data) |
| Wrong order, barriers or waits in the graph | The `graph-trace` step or the [schedule window](./render-graph-schedule.md) |
| Vulkan or D3D12 misuse suspected | `native-vulkan+core-validation`; [validation](./dclf-validation.md#the-vulkan-validation-layer) |
| Stutter, low frame rate | [Performance](#performance) |
| Growing or high memory | [Memory](#memory) |
| A crash, hang or lost device | [Crashes, hangs and lost devices](#crashes-hangs-and-lost-devices) |
| A problem on a player's machine | Ask for a [diagnostic capture](../dclf-test-build.md): one zip with logs, settings, timings and the scene's state |

## Wrong pictures

- Compare with `d3d11` from the same save, place, hour and weather: stop time and AI first, as `quick` does.
  `python tools/cs-test/shotdiff.py a.png b.png diff.png` shows where two pictures differ.
- Two runs of one build differ too (eye adaptation, wind, NPCs). Check that a difference repeats before you call it a defect.
- Look at an intermediate target instead of the frame: `do = "shot"`, `arg = "normals@normal"`. The targets are listed under
  [Bursts and flicker](../../tools/cs-test/README.md#bursts-and-flicker).
- Switch features off in the same run with `feature` and `dclf:<toggle>` steps and take a shot after each. Use
  `cs_test.py sweep` for one run per feature.
- Iterating on a shader needs no restart: [hot reload](./dclf-hot-reload.md). To show that a refactored shader is unchanged, see
  [shader-workflow.md](./shader-workflow.md#verifying-refactors) and [shader-runtime-ab.md](./shader-runtime-ab.md).
- On RDNA2, read `AGENTS.md`'s rule on `||` guards first: that compiler fault looks like bad data.

## Flicker

Ordinary shots are about a dozen frames apart and miss a fault that lasts one frame. Choose by the situation:

| Situation | Tool | Config |
|---|---|---|
| You know the place, the camera is still | `burst`: every frame for up to 600 frames, scored | `flicker-scenes` |
| The camera moves, or you don't know where it happens (graph modes) | **FlickerScope**: aligns frames to one view, so motion doesn't count | `flickerscope-scenes`, `flickerscope-cellfly` |
| A person plays and looks for it | `flicker-watch`: scores every frame until the game closes | `flicker-watch` |
| It only shows while turning | a `mouse` step with `sweep:`, the watch with `:record`, then `cstest.revisit` | `particle-camera` shows the step |
| `d3d11` | `burst` or `flicker-watch`: FlickerScope needs the render graph | `d3d11+flicker-scenes` |

The usual hunt with FlickerScope:

```
python tools/cs-test/cs_test.py run native-vulkan+flickerscope-cellfly --stage mine      # the whole flight, once
cd tools/cs-test
python -m cstest.flickerscope <run folder>              # the events, strongest first
python -m cstest.flightpath <run folder> --events       # which flight segment each one is in
```

1. Look at the strips in `flickerscope/<name>/crops/`. They show the frames before, during and after each event.
2. Replay only the segment that shows it: `--set fly.segment=2`.
3. Run it twice and compare with `python -m cstest.flickerdiff <run A> <run B>`. Events in both runs depend on the place. The
   others point to timing or threads.
4. Point an instance at an earlier target (`source=normal`, `source=shadowmask`) to find the first pass that flickers.
5. After the fix, run the same segment again.

Some events are real motion: an object that passes close to the eye, fire, a fight. Judge by the strip, not by the count.
All options are in [FlickerScope](../../tools/cs-test/README.md#flickerscope).

## Looking at GPU data

From the least effort to the most:

1. **Existing reports.** `--set env.CS_DCLF_STATS=1` logs DCLF's counts every 300 frames, and `CS_DCLF_PARITY=1` compares what it
   draws with what it should ([switches](./dclf-validation.md#switches)).
2. **A target as a picture:** `shot` or `burst` with `@<target>`.
3. **The schedule.** A `graph-trace` step writes every epoch's passes, barriers and cross-queue waits at the next frame.
4. **A diagnostic capture.** The `capture` step or the menu button. It times every pass and audits the placement rows, palettes and
   textures the frame draws with.
5. **A readback of your own,** for a value no report has. Write the value to a small buffer in the shader and copy it out with
   `org::RunReadback` (`extern/OpenRenderGraph/include/Render/RunReadback.h`).
   - The copy belongs to the graph's kept recordings, and the CPU reads it when the same slot runs again, some frames later.
     Nothing waits for the GPU. Never add a map or a flush that waits: it hides the timing faults you are looking for.
   - Every result has a stamp that says which run wrote it. Compare it before you believe a value.
   - Examples: `Diagnostics/Draws/CullCounters.cpp` (DCLF) and the wrapper in `PostProcessing/ORGPostEffect.h`.
   - Keep it in your branch only, or behind a switch.
6. **RenderDoc** captures the next frame with a `call` step (`arg = "renderdoc.capture"`). In the native modes it captures the render
   graph's device, if your RenderDoc version supports the device's descriptor extensions. In `guest` the graph turns itself off while
   RenderDoc is loaded, so use `d3d11` for DXVK captures.
7. **The driver's shader code,** when the HLSL is right and the result isn't: `BASICRHI_VK_DUMP_ISA=<folder>`.

In a running game, the DevBench tools (`communityshaders.*`) take the same commands as the steps (`communityshaders.dclf`), change
settings, reload pipelines and read the schedule. They suit exploring. For anything you want to compare, write a config: a
script that steers the game from outside races the frames.

## Performance

1. **Get the numbers right first** ([Timing runs](./dclf-validation.md#timing-runs)). No validation, no parity, nothing else busy on
   the machine, the same card, and alternating runs: A, B, A, B. Two runs of the same build can differ by more than your change.
2. **Frame rate:** `<mode>+perf-taa`, then `python tools/cs-test/perfwindow.py <run folder>...`.
3. **Find the side.** A long frame with little render thread time is the GPU's or a wait. A diagnostic capture's `frames.csv` and
   `gpu-summary.txt` show both.
4. **CPU:** `[profile]` runs Tracy or AMD uProf over a marked window ([Profiling](../../tools/cs-test/README.md#profiling)).
   `--set cs.stall_probe=true` with `stall-walk` and `stall.py` finds single long frames.
5. **GPU:** [Nsight Perf](./nsight-perf.md) for counters per pass on NVIDIA. On AMD take an RGP profile and read it with
   [tools/rgp](../../tools/rgp/README.md). On Intel, turn on the "Intel GPU capture" setting (or `CS_INTEL_GPU_CAPTURE=1`): a
   diagnostic capture's `intel/passes.csv` then has the driver's counters per pass, and the log each pipeline's SIMD width and
   scratch memory. On Linux the driver hides its counters until `sysctl dev.i915.perf_stream_paranoid=0` (with the xe kernel driver,
   `dev.xe.observation_paranoid=0`) is set, before the game starts.
6. **Uneven motion at a good frame rate:** `smooth.py`, `judder.py` and [tools/pacing](../../tools/pacing/README.md).
   From a user, a diagnostic capture's `motion/` folder ([the bundle](./diagnostic-capture.md#the-bundle)).

Report what your change adds or saves in its own passes, hooks or jobs. A whole frame includes the engine and hides it.

## Memory

- `CS_AB_PROBE=1` writes memory use every second, and `compare.py <run>...` prints it at each mark. `flight-mem-quick` is the
  short run for growth.
- `vram-riverwood` dumps who holds the video memory. A diagnostic capture's `memory.json` says whether it is video memory, shared
  memory or the process's own.
- Video memory over budget makes passes slow without any error: [vram-spill-lab.md](./vram-spill-lab.md).
- What CS still holds after a world's end, and which caches grow: the holder table's census and checks
  ([lifetimes.md](./lifetimes.md)); `vram-menuhold`, `holders-stress` and `vram-loop` run them.

## Crashes, hangs and lost devices

**First copy the run folder.** For a crash without a finished run, also copy the logs from the slot's `home` folder
(`cs_test.py status` names them): the next run in that slot deletes them.

| Outcome | Look at |
|---|---|
| `crashed` | The `[CRASH]` lines, the crash logger's file, `CommunityShaders.dmp`: [CPU crashes](./dclf-validation.md#cpu-crashes) |
| `hang` | `CommunityShaders-Hang-<time>.txt`, the stuck thread first: [Hangs](./dclf-validation.md#hangs) |
| `device-lost` | `fault` in `result.json` (address, markers), then [GPU crashes](./dclf-validation.md#gpu-crashes) |
| `failed` with `fatal:` | The message names the rule that was broken. These stops are deliberate. |

- `dxvk.debug = "hang"` is on in every run and records how far the GPU got. Don't switch it off in a run that is meant to catch a
  lost device: without it the loss says nothing.
- Then run the same steps with `--set org.validation=true` (native) or `--set dxvk.debug=validation` (guest).
- Leave the menu's "Crash dump (RGD)" mode off. On an RX 7800 XT, AMD's crash capture froze the game at start or crashed it at its
  first pipelines, and the PC once crashed while AMD's tool was starting ([details](./dclf-open-defects.md#crashes-and-hangs)). The
  RGP profile mode worked in a small test program.
- The GPU memory ledger names memory that was reused or freed while the GPU still used it. Runs that are not timing runs have it at
  `ORG_GPU_LEDGER=2`, and the summary line counts its findings; a device loss or a GPU stall also leaves `GpuLedger-<n>.json` beside
  the log. It is only in builds with `CS_GPU_LEDGER` (lab, Dev-Fast and debug builds). For a fault that needs full speed, compare
  with `--set env.ORG_GPU_LEDGER=1` and `0`. `extern/OpenRenderGraph/docs/gpu-memory-ledger.md` describes the checks and the report.
- `ORG_RELOCATION_POISON=1` and `BASICRHI_VK_VIEW_REF_POISON=1` turn late reads of freed memory into visible faults.
- An intermittent fault needs many runs. At one loss in twenty, 14 clean runs are a coin toss and about 60 are 95 % sure. Run the
  unfixed build again at the end, to show that it still fails.
- If the render graph itself is suspected, reproduce it in OpenRenderGraph's own tests, without the game.

### Page heap

Windows page heap puts every heap block at the end of its own page, so a write past a block's end, or to a freed block, stops the game
at the instruction that does it. Use it for heap corruption that shows up far from its cause.

1. Turn it on in PowerShell as administrator. It is limited to the two lab slots' copies of the game; the installed game is not
   affected. Change `D:\CSLab` if your lab is elsewhere.

   ```powershell
   $k = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options\SkyrimSE.exe'
   if (-not (Test-Path $k)) { New-Item $k | Out-Null }
   Set-ItemProperty $k UseFilter 1 -Type DWord
   foreach ($n in 0, 1) {
       $s = New-Item "$k\CSLabSlot$n" -Force
       Set-ItemProperty $s.PSPath FilterFullPath "D:\CSLab\slots\$n\game\SkyrimSE.exe" -Type String
       Set-ItemProperty $s.PSPath GlobalFlag 0x02000000 -Type DWord
       Set-ItemProperty $s.PSPath PageHeapFlags 3 -Type DWord
   }
   ```

2. Run the `page-heap` config: `cs_test.py run native-vulkan+page-heap` stays in the world for a minute and exits. For another test's
   steps, add its config after it and raise its time limit: `native-vulkan+page-heap+<config> --set run.timeout_s=3600`.
3. Read the result. A bad write ends the run as `crashed`, and the crash logger's file in the run folder has the stack of the code that
   did it. `[PAGEHEAP]` lines in `CommunityShaders.log` are bad reads by the game or another mod that were let through.
4. Turn it off again. While it is on, every run in those slots is slow and large.

   ```powershell
   $k = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options\SkyrimSE.exe'
   foreach ($n in 0, 1) { Remove-Item "$k\CSLabSlot$n" -ErrorAction SilentlyContinue }
   Remove-ItemProperty $k UseFilter -ErrorAction SilentlyContinue
   ```

A start to the world takes about 4 minutes, and the game uses over 40 GB of memory, so run one at a time. Frame times mean nothing.

The config changes four things, so a run differs from a normal one:

- Engine Fixes uses the Windows heap (`data/ef-crt`). With its own allocator, page heap can't see the game's blocks. The copy of
  `EngineFixes.toml` there has to follow the mod's when the mod is updated.
- Bethesda.net is off: the game reads past the end of its reply at the main menu.
- `CS_PAGE_HEAP_READS=log` lets bad reads by the game, other mods and the driver go on. Set it to nothing to stop at them too.
- The hang watchdog waits 10 minutes.

Not checked: what follows from a bad read that was let through, and later reads of the same page; overruns of under 16 bytes that stay
in a block's alignment padding (noticed only when the block is freed); pools and arenas that the game, mods or we carve out of a
larger block (only the whole block is guarded); and GPU memory. The game's main, scrap, Scaleform and Havok heaps are guarded, because
Engine Fixes passes each of their blocks to the Windows heap.

Don't attach a debugger in native mode: the game stops with `0x80000003` when the render graph is set up.

## Sharing one machine

Several people or agents can use one lab. The locks and holds are described in
[Sharing the lab](../../tools/cs-test/README.md#sharing-the-lab-holds-instead-of-messages).

- Give every stage its own name, and pass `--wait 3600` so a run waits for a free slot.
- Build through `tools\lab-build.cmd`, which waits while somebody measures.
- Measure with `run.timing = true` or a hold. Use `--set run.exclusive=true` when no other game may run.
- Set `CS_TEST_BACKGROUND=1` so runs don't take the focus.
- Stop only what you started. `status` says whose run is whose.

## Reporting a result

Give the run folder's name, the build, the mode, the graphics card, what you saw and what you did **not** test. Add a defect you
leave open to [dclf-open-defects.md](./dclf-open-defects.md) with the command that shows it.
