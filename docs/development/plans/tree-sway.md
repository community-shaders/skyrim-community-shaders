# tree-sway: near trees did not sway in graph modes

Lead `treesway`, 2026-12-10, branch `fix/tree-sway` from 2667f8547e. Open defects "Near trees may not be in DCLF's tree
table (unchecked)" and "Stood-in BSTreeNode trees on the tree manager's list"; `plans/tree-clocks.md`, "Left".

## Finding

Near trees did not sway in native Vulkan (and, by the same path, native D3D12 and guest). Measured at Riverwood with a
new config, `tree-sway` (below): the young riverside tree's leaves moved no more than the still wall beside them in native
Vulkan, while d3d11's swayed.

| Run | Leaves: step / drift / moving | Wall (control): step / drift / moving |
| --- | --- | --- |
| `ts-d11` (d3d11) | 1.82 / 10.80 / 31.5% | 0.34 / 2.06 / 1.3% |
| `ts-vk-before` (native Vulkan, base) | 0.32 / 2.58 / 7.0% | 0.31 / 1.92 / 1.1% |

(240-frame bursts; `sway.py`, leaves box 100,0,860,400, wall box 800,150,1300,600. Step: mean absolute 8-bit luma change
between consecutive frames; drift: the largest mean change from the first frame; moving: the share of pixels whose luma
spread over the burst passes 24.)

## Cause

The 1764 nodes the previous lead counted are not `BSTreeNode`s. The tree manager puts a node on one of its two lists by
exact class (`skyrim-engine-notes.md`, "Tree manager list (T7b5)"): `BSTreeNode` on the tree list, `BSLeafAnimNode` on
the animation list. The "owned trees off it" count is the animation list's, so they are `BSLeafAnimNode`s; the tree list
count ("stood-in BSTreeNodes") was 0. The older open-defects entry is right: this load order (Nature of the Wild Lands) has
no `BSTreeNode`.

Their geometry is TreeAnim, and the engine's tree animation reads them as well as `BSTreeNode`s: SetupGeometry case 0xc
takes the fade node through BSFadeNode vtable slot 0x3F, `AsLeafAnimNode` (DCLF's port called it `AsTreeNode`), and the
fields it reads (+0x158 to +0x168) are `BSLeafAnimNode`'s. `BSTreeNode` derives from `BSLeafAnimNode`.

DCLF's tree table listed a member only when its fade node's capture kind had `kKindTree` (`netimmerse_cast<BSTreeNode*>`).
Every leaf-anim tree therefore drew the nodeless wind entry (timer 0, amplitude 1: no motion), and since DCLF also takes
its stood-in roots off the animation list, nothing advanced their clocks either.

## Fix

-   The scene capture marks a node `kKindLeafAnim` when it is a `BSLeafAnimNode` (so also a `BSTreeNode`); the Api mirrors
    it as `kMirroredKindLeafAnim`. `ListTree` lists a TreeAnim member under its fade node when the node has that bit.
-   The seed's `animated` (whether TreeWindCS advances the clock) follows the list the engine would use: a `BSTreeNode` by
    the near loop's rule as before (bones and the multibound's cull result), a `BSLeafAnimNode` whenever its reference has
    a base form (the animation list's rule). The gust and its range are the same for both.
-   The report gets a `tree table` line: listed tree nodes, members under one, nodeless members.
-   `DeriveTreeAnim`'s downcast is named for what it is (`AsLeafAnimNode`); the comments that said BSTreeNode now name both.

## Evidence

`tree-sway` (new): Riverwood's river spot looking north in first person (so the view does not depend on the third-person
camera's distance, which differed between runs), time stopped, AI off, SkyrimOvercastWar locked (`000D299E`, wind speed 89
of 255 in Skyrim.esm, no precipitation). Three 100-frame bursts about 5 s apart, every PNG kept. `sway.py` scores the young
tree's leaves (box 100,0,860,400, over still rock and wall, above the grass) and the wall as the still control
(800,150,1300,600). Step is the mean absolute 8-bit luma change between consecutive frames; moving is the share of pixels
whose spread over the burst passes 24.

| Run | Leaves step, bursts 1/2/3 | Leaves moving | Wall step |
| --- | --- | --- | --- |
| `ts3-d11` (d3d11) | 0.42 / 1.02 / 2.91 | 9 / 22 / 40% | 0.31-0.38 |
| `ts3-vk-after` (native Vulkan) | 1.59 / 0.42 / 1.79 | 33 / 9 / 36% | 0.31-0.34 |
| `ts3-d12-after` (native D3D12) | 1.00 / 0.63 / 1.39 | 22 / 17 / 30% | 0.26-0.33 |
| `ts3-guest-before` (guest, base) | 0.21 / 0.25 / 0.29 | 1 / 1 / 5% | 0.31-0.35 |
| `ts3-guest-after` (guest) | 0.64 / 1.92 / 0.57 | 14 / 23 / 18% | 0.26-0.39 |

One 240-frame burst each on the base build: `ts-d11` leaves 1.82 (moving 31.5%), `ts-vk-before` 0.32 (7.0%), the wall
0.34 and 0.31. So before the fix native Vulkan and guest leaves moved no more than the still wall; after it every mode sways
inside d3d11's range. The bursts vary as much within one mode as between modes because the gust that scales the sway is a
wave of each tree's clock (`FUN_140438950`), so the comparison is of ranges, not of one burst. Crops of d3d11's and native
Vulkan's third bursts show the same branches swinging by similar amounts.

The `tree table` line in every fixed run: 1768 trees clocked, 1768 members under one, 0 nodeless (before: every member
nodeless). The animation list line still reports 1764 owned nodes off it, 0 stood-in BSTreeNodes. Guest's runs turn Cloud
Shadows off (see Left). No new error lines: the 32 `GraphHost: CurrentRun() was asked outside every run window` lines come
with `dclf.stats` (after the shadow epoch report) and are in the base build's stats run too.

### Decision 491's carry with real trees

A temporary probe (logged each render whose TreeWindCS takes clocks from the carry; not committed) in a native Vulkan run with
`CS_DCLF_TABLE_START=small` saw one carry: render 492, during Riverwood's load after the coc, with 3107 tree slots (the save
area's 1339 trees still retiring and Riverwood's being listed). It ran with live clocks without an error line or a device loss,
and the bursts after it sway as the others. It could not be shown to prevent a visible snap: the clocks
carried were the departing trees', and no still view in the lab keeps its trees listed across a growth.

## Decisions taken without the user

-   Measured by pixel motion in bursts against a still control region, in first person, rather than by vertex capture: the
    defect is all or nothing (no sway at all), which the bursts show plainly.
-   A leaf-anim tree's clock runs every frame. The engine advances an animation-list node only while the last main cull
    accumulated it; no cull reaches a stood-in root, and pausing a hidden tree's clock only shifts its phase.
-   `BSTreeNode` handling is unchanged (its near-list rule, the T7b5 list loop); there are still none in the lab's load
    order to check it with.

## Left

-   Decision 491's carry has run once with live clocks (above) but its no-snap property is not shown in game.
-   Guest stops with a fatal tap error in SkyrimOvercastWar at Riverwood on the base build: "Cloud Shadows (cs.cloud-shadows)
    drew a cloud layer's occlusion on D3D11" (`ORGCloudShadows.cpp:703`, frame 801, 205 frames after world-ready). Not chased
    (not a tree defect); the guest tree runs turn Cloud Shadows off. Reproduce: `guest+tree-sway` without
    `--set features.CloudShadows=false`.
-   `BSTreeNode` trees (the near loop's rule, the T7b5 list loop) are still unchecked in game: none in the lab's load order.
