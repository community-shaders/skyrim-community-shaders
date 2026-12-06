# keptlist2: the D3D12 kept-list hang, second attempt (2026-12-06)

Lead `keptlist2`, branch `fix/d3d12-kept-lists-2` in `org-port-worktrees/wt-a`, base org_integration 384035156. ORG branch
`fix/d3d12-kept-lists-2` (the workaround removal from `_notes/keptlist/`). Stage `keptlist2`. Scratch configs, scripts and
logs: `org-port-worktrees/_notes/keptlist2/`.

## State

- Not reproduced in this session's runs (see Runs). The cause is not found and the workaround (decision 413) stays. The
  removal patches, rebased on 384035156, are in `_notes/keptlist2/workaround-removal-{cs,org}.patch`; the session's
  keptlist2 builds carried them. 74 runs, no hang (stopped at the user's limit of about 100 without a repro).
- Committed for the next attempt: the test commands `org.rebuild-epochs` and `org.alias-jitter`, the ORG alias jitter switch,
  the BasicRHI stall report's GPU readback of counted indirect arguments (built, never fired: no stall), and the cs-test
  save fix.
- Stress config `_notes/keptlist2/toggle.toml` (made by `gen_toggle.py <cycles> <gap>`): clouds-layers' scene with the camera
  on the sky, then Volumetric Clouds toggled every 60 frames, 150 cycles. Each toggle should rebuild epochs 13 and 14 together.

## Evidence from kl-c1 (keptlist's hang)

- The stall report's indirect words for the stuck submissions are all sane (no large counts, nothing changed since the
  submission). The DCLF deferred-range draws are counted from GPU-written buffers, which the report cannot read.
- The attach that preceded it: epochs 13 and 14, "a client registered since the build", 2 s after the clouds were turned on
  and the camera pitched up (sun and glare in view), 1 s after a coc load (SSGI and Skylighting reset).

## Raising the hit rate

- The hangs follow an attach of epochs 13 and 14 alone ("a client registered since the build": two ImageSpace world-scope rows
  that appear after a load), while every other epoch keeps its graph and its kept lists. That attach happens about once per
  run.
- Volumetric Clouds toggles (toggle.toml, kl2-t1) rebuild epochs 10-19 together almost every time (590 attaches, only 1 of
  13 and 14 alone), so the other epochs keep no lists across the attach. Not useful.
- New test command `org.rebuild-epochs=<e>,<e>` (OrgCommands.cpp) builds the named epochs again. rebuild.toml
  (gen_rebuild.py) asks for 13,14 every 30 frames, 400 times a run.
- kl2-r1 to r4: 1,600 joint attaches of 13 and 14 alone, no hang. An identical rebuild places every region where the old build
  had it, so nothing changes for the GPU. The real attach changes the graphs (clients come and go), so placements move.
- New debug switch `org.alias-jitter=1` (ORG `diagnostics::DiagnosticFrameAliasJitter`): every other frame arena reservation is
  shifted 4 MB, so each identical rebuild places its regions over other bytes. rebuild-jitter.toml turns it on before the
  rebuild loop (series3.sh).
- kl2-j1 to j4: 1,600 jittered joint attaches, no hang. The jitter acted: epoch 13's region alternated between offset 0 of
  one block and a new block shifted 4 MB (epoch 14 reserves nothing in the arena). Changed alias placement is not the trigger.
- Both kinds of rebuild also change the water segment's rows as kl-c1's attach did (`...a07fffc3 <-> ...c19fffc3`, about 80
  of 400 attaches a run), so the composition change is covered too. kl-c1's hang began within 0.2 s of its attach
  (14:24:25.44; no present after about 14:24:25.6). The trigger is narrower than the attach: a timing window.
- BasicRHI stall report: for each unfinished ExecuteIndirect whose words are GPU-written, it now copies the argument range and
  the count back on a copy queue and logs the count and the largest words ("GPU readback").
- Read: aliased backings enter every execution from Undefined with sync All, in their body barriers; continuing aliases get
  their entry at each submission. A kept list therefore bakes no discard that depends on its byte neighbours. Open: two
  regions of different lanes share bytes by span alone, and sync All orders only the same queue.

## CPU load

- kl-c1 (the hang) was lightly loaded: other processes peaked at 10.4 of 16 CPUs, saturated for 1 s in the world. kl-c5 to c7
  passed with builds saturating 28-39 s (10.0-10.9 CPUs). kl-a1 (attach-loop, a crash, not a hang) had 43 s.
- `_notes/keptlist2/burn.py <n> <normal|below> <s>` spins n processes (stops at `burn.stop`); `series4.sh` starts it with each
  run (BURN, PRIO) and records the run's cpu_load. Normal priority stands for a build's compilers.
- 12 spinners: 5-9 s saturated a run, up to 12.5 CPUs (kl2-L1..L20). 16 spinners: 20-28 s, up to 15.3 CPUs (kl2-H1..H15).
  Every L and H run had the 13+14-alone attach. No hang.

## What may have differed in the runs that hung

How a future lead could test each:

- CPU saturation from builds. kl-c1 was barely saturated, and 35 loaded clouds-layers runs and the loaded rebuild runs passed.
  Unlikely alone. Test: `series4.sh` with BURN=16, or a real Opt build, over more runs.
- Ordinary clouds-layers (one attach, a coc load 1 s earlier, the camera pitched to sun and glare) vs the stress configs.
  The stress configs attach thousands of times but without the load just before. kl-c1's attach came 7 s after the post-load
  full attach and 1 s after the load's SSGI and Skylighting reset. 55 clouds-layers runs here passed. Test: a config that
  loads (coc) and turns the camera to the sun repeatedly, so each cycle ends in the real "client registered" attach.
- Build, base and switches. kl-c1: CS f60112fc8, ORG 548b78be (fix/d3d12-upload-submits), BasicRHI 3d88a38f, with
  `org.d3d12_keep_lists` (keeps by switch). Since then ORG gained only fe6bd17 (the recording's barrier fold is cached; the
  same barriers) and BasicRHI only diagnostics. kl2-O1..O15 ran the keptlist stage (ORG 548b78be, BasicRHI 95a6061, switch on):
  no hang. Test: stage f60112fc8 exactly and run clouds-layers with the switch.
- Shader cache and compile activity. kl-c1 was warm: 802 + 2135 + 8138 shader store hits, nothing compiled; the ORG pipeline
  cache served all 5816 pipelines and DCLF precompile finished 18 s before the attach. Ruled out for kl-c1. Test: a run after
  `--shader-cache cold`, or after clearing the ORG pipeline cache.
- Save and scene. kl-c1 loaded the lab character's autoload save, as every run here does (the user's new saves were moved
  aside and pick_save now skips other characters). Same scene, same steps.
- Frame pacing. kl-c1 ran at 113-153 fps (CS_UPSCALE_UNFOCUSED, background), as these runs do. The pacing of the earlier decision-413
  hangs was not checked here. Test: foreground runs (no CS_TEST_BACKGROUND) and a frame cap.
- First run after a stage. kl-c1 was the first run of its batch, right after staging; c2..c8 passed. With warm caches,
  restaging the same DLL changes nothing seen in the log, so it was not tried. Test: stage a changed DLL before each run.
- Other machine activity at 14:24 on 12-05 (other leads' games in other lab slots, GPU memory pressure from them). Not recorded
  in the run. Test: run beside a second slot's game.
- Timing inside the frame. The hang began within 0.2 s of the attach, and both kinds of forced rebuild covered the same
  composition and placement changes without a hang: the window is narrow (GPU progress vs the attach).
- The load loop (`gen_loadloop.py`, kl2-LL1..LL3): repeated loads give full attaches of epochs 12-19, and the 13+14-alone
  attach still comes once a run, after the first load (the ImageSpace world-scope rows change once). Loads cannot repeat it;
  `org.rebuild-epochs=13,14` stands in for it. Test: a debug spin in the
  attach (before the revision switches in) or after the first submission of the new builds, to widen it.

## Other findings

- Survival Mode prompt (user report): the user's new-game saves (character D0FEBED7) were the newest, and autoload copied
  them into the slot. Moved to `C:\Modding\CS-AB\saves-aside`. cs-test's pick_save now autoloads the newest save of the lab
  character 00000000 and logs the newer ones it leaves out (commit e07f9de0a).
- Cloud slide with camera motion (user report): not reproduced. slide2.toml takes a 40-frame burst right after a 20 degree
  turn. Measured per frame, the sky moves with the world on native-d3d12 (kl2-s2-d12) and native-vulkan (kl2-s2-vk). Once
  the camera settles, two shots 20 degrees apart show the sky moved 344 px. On D3D12 the whole frame overshoots about 40 px
  and settles by frame 18 (Vulkan by frame 7): camera timing, not the clouds.

## Runs

| Run | Build | Config | Result |
| --- | --- | --- | --- |
| kl2-t1 | removal | toggle.toml | passed; 1 attach of 13+14 alone |
| kl2-s2-d12, -vk | removal | slide2.toml | passed; no cloud slide |
| kl2-r1..r4 | removal + rebuild-epochs | rebuild.toml | passed; 1,600 joint attaches, no hang (r1 saturated by others' build, 12.8 CPUs) |
| kl2-L1..L20 | removal | clouds-layers, 12 normal spinners | passed; 5-9 s saturated, up to 12.5 CPUs |
| kl2-H1..H15 | removal | clouds-layers, 16 normal spinners | passed; 20-28 s saturated, up to 15.3 CPUs |
| kl2-O1..O15 | keptlist stage (ORG 548b78be), keeps switch on | clouds-layers | passed |
| kl2-JH1..JH3 | removal + jitter | rebuild-jitter.toml, 16 normal spinners | passed; 1,203 attaches, 211-214 s saturated |
| kl2-B1..B5 | removal | clouds-layers, 16 below-normal spinners | passed; 20-22 s saturated, up to 13.5 CPUs |
| kl2-LL1..LL3 | removal | loadloop.toml | passed; one 13+14-alone attach a run |
| kl2-j1..j4 | + alias-jitter | rebuild-jitter.toml | passed; 1,600 jittered attaches, no hang (j1 saturated by others' build, 12.9 CPUs) |
