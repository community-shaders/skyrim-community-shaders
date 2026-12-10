# quick-refs: the quick config's reference shots and the autoloaded save

Lead quickrefs, 2026-12-10, branch `fix/quick-refs` from 20b386ee5f (`feat/render-camera`, decisions up to 511). Several leads
saw `quick` fail its reference shot that day in ways their changes could not cause (e11blue, vrambudget, presentwrites).

## Cause

The scene changed, not the image. `game.save = "autoload"` (base.toml) loaded the lab character's newest save
(`lab.pick_save`). The reference shots and the pinned scenes' positions (`update-cap30.toml` and the others: "Save95's player
location") come from Save95, the guard fight outside Honningbrew Meadery (2026-11-25). The user then played the lab character
and saved: Save96 (12-06), Save97-99 (12-08/09), Save100-101 in Dragonsreach and Save102-104 (12-09, 23:02-23:18), the last
in the ruins by Whiterun's river with no guard. From that evening every `autoload` run started there.

The shot check is coarse (`cstest/shotref.py`): a shot fails on more than 33 of 144 wrong tiles or a mean lightness 20 away.
Against the Honningbrew reference the Save104 shots correlate at 0.08-0.11 (an unrelated picture), with 27-37 wrong tiles,
always the same ones (bright sky and grass top left, dark wall right, flat road bottom left). So they passed or failed by a
few tiles of exposure and motion blur, which looked like flakiness. native-d3d12's Save104 shot is a little brighter than the
other modes' (179-182 against a reference of 159), so it failed on lightness every time.

The 4K to 1080p move (8d1c1051f5) explains the earlier failures of the day ("size 3840x2160, reference 1920x1080": branches
from before it). No commit changed the image.

## Fix

`game.autoload_save` (base.toml) names the save "autoload" loads, Save95. `pick_save` copies it into the slot, so Start On Save
loads it as before (the load path does not change; a named `game.save` still turns Start On Save off). Empty, it falls back to
the newest lab save. A pin whose file is gone fails the run ("save ... not found"). The graph modes' references are not touched: they
already show Save95.

Decisions (the user was away):

1. Pin the save in base.toml rather than in `quick` alone: every config that says "the autoloaded save" (about 30 with
   `shot_refs`, the pinned scenes' `setpos` coordinates, `shadow-pose`, `profile-scene`, `flicker-scenes`) depends on it.
2. Keep Save95 rather than re-accept everything on Save104: the references (160 keys, 2026-11-26 to 12-01) and the configs'
   coordinates were made on Save95, and the user's newer saves look like play, not a new test scene.
3. Also hold `quick`'s scene. With the save pinned the graph modes already matched their references (0-1 wrong tiles), but
   d3d11 had no reference, and its shot, 60 frames after world-ready, fell in the load's fade-in (mean luma 27-57 against
   about 103 in the graph modes): D3D11 runs more frames a second. `quick` now stops the fight (`tai`, `tcai`), holds time
   (`set timescale to 0`), closes the Health Low tutorial and shoots 6 s after world-ready (`wait = "elapsed"`). The graph
   modes' references still match it, so only `d3d11+quick/start` is new (accepted from `1210-184856-quickrefs-d3d11-quick-qr2`,
   looked at). No weather lock: time is held, and the save's weather is what the references show.
4. Thresholds untouched.
5. Runs went through the worktree's `tools/cs-test` (it holds the harness change), with `CS_TEST_LAB_HELPER` pointing at the
   main checkout's built lab helper. The lab root and shader stores are the same.

## Evidence

Stage `quickrefs` (a61e266002 build, harness from the worktree). Before (12-10, autoload = Save104): wrong tiles 27-37 against
the limit of 33, correlation 0.08-0.11 with the reference, every mode; native-d3d12 lightness 179-182 against 159.

| Run | Config | Outcome | Lightness (ref) | Correlation | Wrong tiles |
| --- | --- | --- | --- | --- | --- |
| `1210-184500-quickrefs-guest-quick-qr1` | save pin only | passed | 159.4 (154.7) | 0.951 | 1 |
| `1210-184520-quickrefs-native-vulkan-quick-qr1` | save pin only | passed | 158.5 (158.3) | 0.932 | 1 |
| `1210-184628-quickrefs-native-d3d12-quick-qr1` | save pin only | passed | 158.9 (159.2) | 0.908 | 0 |
| `1210-184648-quickrefs-d3d11-quick-qr1` | save pin only | no reference | shot in the fade-in (luma 30) | | |
| `1210-184856-quickrefs-d3d11-quick-qr2` | final | reference source | | | |
| `1210-184916-quickrefs-native-vulkan-quick-qr2` | final | passed | 158.5 (158.3) | 0.928 | 0 |
| `1210-185243-quickrefs-native-vulkan-quick-qr4` | final | passed | 158.5 (158.3) | 0.929 | 0 |
| `1210-185042-quickrefs-guest-quick-qr3` | final | passed | 158.5 (154.7) | 0.948 | 0 |
| `1210-185323-quickrefs-guest-quick-qr5` | final | passed | 158.5 (154.7) | 0.947 | 0 |
| `1210-185122-quickrefs-native-d3d12-quick-qr3` | final | passed | 158.2 (159.2) | 0.934 | 0 |
| `1210-185405-quickrefs-native-d3d12-quick-qr5` | final | passed | 158.3 (159.2) | 0.931 | 0 |
| `1210-185205-quickrefs-d3d11-quick-qr4` | final | passed | 157.5 (157.4) | 0.999 | 0 |
| `1210-185446-quickrefs-d3d11-quick-qr6` | final | passed | 157.5 (157.4) | 0.999 | 0 |
| `1210-185524-quickrefs-native-d3d12-quick-qr6` | `native-d3d12-quick` alias | passed | 158.5 (159.5) | 0.933 | 0 |

## Left

- Configs written on 2026-12-10 against Save104 (`campin`, `camera-brightness-sun`, the seeded flights `cellfly`, `flycrash`,
  `flyjitter`, `flight-mem`, `vram-budget-flight`, `cellload`) now start from Save95. The flights' later legs are the same
  (absolute random points); only the first leg starts from Save95's spot, a short way from Save104's. Their notes' numbers
  were measured from Save104.
- In Save104's scene, native-d3d12's quick shot was about 20 luma brighter than guest's and native-vulkan's (mean 130-133
  against 113; runs `1210-182501-e11blue-native-d3d12-quick-q`, `1210-182609-e11blue-native-d3d12-quick-q2`, 1 s after
  world-ready). In Save95's scene the three agree within 1. Not chased: it may be adaptation starting from another value
  in that bright view, or a real D3D12 difference there.
- 30 harness tests fail before and after this change (the fixture's saves have no lab character id, so `pick_save` finds
  none); not touched here.
