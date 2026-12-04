# Drawcall Limit Fix: open defects

This file lists Drawcall Limit Fix's open defects, failing checks, open crashes and accepted differences. Each entry says how
to reproduce it or which check shows it. How DCLF works is in [dclf-architecture.md](./dclf-architecture.md). The switches
and report lines named here are described in [dclf-validation.md](./dclf-validation.md).

## Fixes built but not confirmed in game

The fixes below are in the code. No recorded run has yet shown the check that confirms each one.

-   **Graph-mode water under structures darker than D3D11, and dark blotches on Lake Ilinalta: SSR rays started at the river
    bed** (lead ssrgap, `plans/ssrgap.md`). The engine's water mask writes depth, and the SSR ray march reads that depth as each
    water pixel's start. DCLF's mask only tested depth (a4d58a5e6, to stop bands where the surface landed a step behind it), so
    the march started at the bed below the water: reflections were stretched and hit more often. Water depth sampled at two
    water pixels (bit-encoded): D3D11 0.98125 and 0.97192, guest before 0.98593 and 0.97733. The mask now writes depth 2.5e-7
    farther (SV_Depth, DCLF builds only) so the surface still passes. `river-match` (`sg-base*`, `sg-fix*`, `sg-fin`): SSR alpha
    in the water 97.9 D3D11, 110.3 guest before, 97.3 guest and 98.3 native after (noise 23.1 / 22.8 / 23.7 / 23.3); water
    under the bridge D3D11 87.2-88.4, guest 81.2 -> 84.9-86.6, native Vulkan 85.3-86.6, native D3D12 84.2; native open water
    124.2-125.7 (D3D11 124.2-124.5). pswx's `clouds-water` blotches are gone in guest and native Vulkan (`sg-cw`). Guest's
    open water now reads 128-132: see "Guest's open water is about 4 brighter" below. Confirm after the merge.

-   **The end-of-frame effects stretched the image during a drag with an SDK upscaler** (lead dynresize, `plans/dynresize.md`). With
    the upscaler suspended, the effects whose shaders scale UVs by the dynamic-resolution ratios (tonemap, refraction, depth of
    field, radial blur, double vision, world map) drew over the whole target, so the `dragging` shots were magnified 1.5x per
    effect. They draw in the dynamic-resolution part while it is unlocked (`StepArea::Dynamic`), and a gated pre-copy fills the
    transient scratch around it (without it, black or blue-tinted frames). `drag-still` matches D3D11 in guest, native Vulkan and
    native D3D12 (runs `1203-190411`, `1203-190448`, `1203-190528`); guest `tabout-drag` too. The native size-change case is in
    "Graph-mode port gaps".
-   **Graph water ripples sharper and darker than D3D11** (lead ripples, `plans/ripples.md`). DCLF's scene water read its frame
    textures (refraction, SSR, displacement, flow map) with clamp and point sampling: the material row gave every slot without a
    material texture sampler (0, 0). The water port now sets SetupGeometry's modes (`MaterialPortEvaluation::SetSamplerModes`).
    river-match water Laplacian guest 19.3 -> 18.2, native 19.2 -> 18.5 (D3D11 18.2-18.4); water mean guest 121.9 -> 123.5, native
    117.3 -> 120.0 (D3D11 124-126). Built and measured on the lead's stage; confirm after the merge on guest and native river-match.
-   **Native drew no sun and no sun glare** (lead sunglare, `plans/sunglare.md`). Three causes: the sun's billboard nodes were never
    turned to the camera in native (no engine cull), so the disc and the query quad lay flat; every graph occlusion count read 0
    (the query ring never noted its store, so the stage's move skipped it and the count was read from the staging lease), which
    hid the glare in guest too; and no CS family drew the glare. Fixed: native's sky draws turn billboard leaves to their view's
    camera, the ring notes its store, and a `cs.sky.glare` client draws the glare at the post-resolve's end (third person) or
    over first person. `sun-glare` (Physical Sky off: its procedural sun zeroes the glare) against d3d11 (1203-0638 `sg-nops3`):
    native Vulkan and D3D12 (1203-0649 `sg-final`) match around the sun within run-to-run exposure (D3D12 "sun" rings 153.5 /
    136.8 / 112.5 against 153.6 / 137.0 / 112.8), first person once, no glare facing away; before, native had no sun at all
    (1203-0606 `sg-before`). The sun's query now counts (5819 samples facing the sun). Guest's sun query counts too now (1203-0653 `sg-final-ps`,
    up to 5819 samples). **Check:** the eave shot's partial occlusion (native's glare is a little dimmer there). Guest now loads
    `sun-glare` (entry below), and guest draws the glare since lead guestglare ("Guest drew no sun glare", Fixed and confirmed).

-   **A load after a feature change held its loading screen until every startup pipeline was built** (lead guestload,
    `plans/guestload.md`). `guest+sun-glare` (Physical Sky off) never loaded, three times on 2026-12-03. Cause: Physical Sky off
    changes the Lighting programs, so the driver cache misses every DCLF pipeline. With background compilation, as every cs-test
    run has it, the startup pipeline step's 1,622 builds run during the load, and play's builds queued behind them in one FIFO.
    The load hold waits for the scene's pipelines, and a finished build counts as progress, so it never stalls out. It ended
    0.1 s after the step ended: 31.8 s for a 40.7 s step (1203-1043 `gl-quick-nops2`, guest+quick with Physical Sky off) and
    84 s for a 95 s step (1203-1036 `gl-repro`). That is past cs-test's 120 s load timeout when a run starts cold or has a few
    compiles, and a killed run saves no cache, so the next run is cold again. Fixed: the step's main and shadow builds queue as
    background builds behind play's, and a key play asks for is promoted to the normal queue. After the fix, on a cold run
    (Physical Sky and Skylighting off, 1203-1056 `gl-fix-cold3`, run with a 420 s load timeout to see its end), the hold ended
    3 s after the 1,200-variant shader compile and while the step still built: the step had not finished when the run exited 15 s
    later. Warm, guest+sun-glare loads with a 0.8 s hold (1203-1101 `gl-final`). **Check:** a cold-pipeline load with no shader compile: the hold should end
    well before `pipeline precompile: done`, and that line's "moved ahead" count should be above 0. The cs-test harness also
    throws away a slot's shader cache when another run updated the shared one meanwhile ("slot N's not kept"), so a cold
    feature combination can stay cold across runs. A cold shader compile that holds a load under background compilation is intended (user,
    2026-12-03), so the compile queue stays as it is; lead coldcompile instead checked that no settings change wipes the shader
    store (`plans/coldcompile.md`).

-   **Land quads drew without seams for 1-30 frames after a neighbour's land loaded** (lead loadframes, `plans/loadframes.md`).
    Loading a land record rebuilds its quads and their neighbours, and the rebuilt quad's new weights view had no binding, so its
    seam row was invalid until the import lane answered. The capture now keeps the quad's last complete value until the new
    source's textures are bound (31860a366). Temporary logging showed the hold at work: `native-vulkan+stall-run` (1203-0422
    `lf-seams`) held 39 quads for 376 captures in 17 s, some for 27-30 captures. A brand-new quad still waits for its first
    binding, as it waits for its resources. **Check:** a burst at a cell's edge while cells load (`stall-run` with a burst) shows
    no ground losing its seam blend for a frame.

-   **Stood-in BSTreeNode trees on the tree manager's tree list.** The tree list's loop (`FUN_140437e50`, list `+0x20`) visits
    a tree by its first child's multibound cull result, which no cull refreshes for a stood-in root. A stale "in" animates the
    tree every frame, and a stale "out" freezes it (`skyrim-engine-notes.md`, "Tree manager list (T7b5)"). The fix:
    `TreeAnimation` writes each stood-in tree's multibound result from DCLF's verdict around the loop's call, then restores the
    engine's value. **Check:** in the `tree animation list` line, "loops given DCLF's verdicts" > 0 where stood-in BSTreeNodes
    exist. **Blocked:** no `BSTreeNode` was found at Riverwood, Falkreath, Riften, Raven Rock or Morthal in the test load
    order. `CS_DCLF_TREE_LIST_ALL` stays off until a load order with such trees shows the comparison clean. Checked again 2026-12-01 (lead
    confirm): the test load order's loose meshes hold no `BSTreeNode` (its trees are Nature of the Wild Lands'), and Oculory's
    LOD output adds none, so it stays blocked.

-   **Atmosphere and distant clouds flicker while the player runs (2026-12-03, skyflicker).** In native with Motion Interpolation on,
    the whole sky dipped on each snapshot's first render and climbed back over its repeats. The camera blended while
    `CameraPosAdjust` stayed the snapshot's eye, and shaders take the eye to be at the camera-relative origin (Physical Sky's AP
    shadow, Sky.hlsl, view vectors). The sky root also stayed around the snapshot eye, so clouds shifted every snapshot. The fix makes
    the drawn camera the frame's eye (`FrameCamera::WriteMain`). The sky root, Grass Collision's bodies and Skylighting's occlusion map
    follow it (`plans/skyflicker.md`). interp-sky at cap 30 + lane 20: first-render sky step -8.0 -> +0.1 (`skystep.py`; off +0.5).
    **Check:** the user's movement tests (interp-walk, interp-light and similar) show no sky or cloud flicker.

## Fixed and confirmed in game

Each entry names the runs (`C:/Modding/CS-AB/runs`) and what they showed. Details in `plans/confirm.md`.

-   **Graph modes: the player was not drawn after a long teleport (Bleak Falls Barrow's terrace).** Fixed 2026-12-03 (lead
    bfbplayer, `plans/bfbplayer.md`). After `coc Riverwood` and a setpos to the barrow, DCLF tracked none of the player's
    geometries, so no mode drew him (graph frames drop the engine's own draws). The move detached his root before the new
    cell's category node existed; the new cell's walk then found the root unmirrored and pended it with a capture request, and
    the retry ran in the same batch, still unmirrored, and dropped it for good. Retries now start with the next batch, and an
    unmirrored retry waits again for up to 60 scene frames (the capture landed 9 batches later). New config `bfb-player`:
    terrace shot without the player in guest before (`bp-a`), with him in guest, native-vulkan, native-d3d12 and d3d11 after
    (`bp-fix`); `guest+clouds-water` draws him (`bp-fix`); guest, native and native-d3d12 quick unchanged (`bp-fix`).
-   **Physical Sky's voxel clouds were unshadowed on the graph.** Fixed 2026-12-03 (lead pswx, `plans/pswx.md`, `b822918e5`).
    The voxel lighting cache was made only by D3D11's renderer, so guest and native drew the voxel cloud bright white with contour
    rings. The manager now makes the cache with its placements, and the clouds client rebuilds it when the adopted registration's
    target changes. `clouds-assets`' voxel cloud box: D3D11 155, graph 232 before (`psw-b`), 171 after in all three graph modes
    (`psw-d`); the shading looks alike, the remaining brightness is the dense-cloud entry in "Graph-mode port gaps".
-   **Every native load hold ended by its stall release with 426 objects waiting on "pipeline".** Fixed 2026-12-03 (lead
    settle426, `plans/settle426.md`). The 426 were water shapes. Their Water family keys sat in the pipeline lane's blocked list
    with no family source, because only Community Shaders' compile tasks recorded the family's engine shader and a warm load made
    none. The engine's shader load now records it (`ShaderPrograms::NoteFamilyShader`). Native sun-glare holds end settled:
    Vulkan 5.4 s stall -> 1.36 s (`1203-155538-settle426a-native-vulkan-sun-glare-final`), D3D12 5.4 s -> 2.92 s (`1203-155630`);
    the shots went from "objects waiting: pipeline 930" to "none". Guest and quick holds settle as before; river passes its
    references in both native modes with the water drawn by the water family.
-   **Physical Sky's graph clouds darker than D3D11.** Gone on org_integration 86b9ee075 (lead psclouds, `plans/psclouds.md`);
    no code change. New configs `clouds-sky` and `clouds-sky-cloudy` look up at the clouds in Whiterun at 13:00 with time stopped
    and AI off. In SkyrimCloudy_A, cloud region means (luma) match within 0-4 in every mode, graph modes never darker: the cloud
    body right of the sun reads D3D11 187.6, guest 188.0, native D3D12 187.9, native Vulkan 188.7; the shade-side cloud 141.6,
    145.0, 145.8, 144.9 (`1203-14135*`..`1203-141654-*-psc-cloudy`). With Post Processing mode (Linear Lighting active) the same:
    185.8, 187.5, 189.4 and 141.7, 143.3, 146.2 (`*-psc-cloudy-pp`). Open clear sky in SkyrimClear matches within 1. The old gap
    most likely came from the Vulkan 3D copies vksun fixed: the clouds' ambient source volumes are whole 3D copies.
    Native's sun disc and the cloud around it read a few lower where the camera frames differently; that is framing, not shading.
-   **Vulkan sun region brighter than D3D11 and D3D12.** Fixed 2026-12-03 (lead vksun, `plans/vksun.md`). Not the sun or glare
    draws: BasicRHI's Vulkan backend kept a 3D texture's depth as 1, so whole-texture copies took slice 0 only. Exponential Height
    Fog's froxel history (about 96% of each froxel) kept zeros, so native Vulkan and guest drew a few percent of the fog's in-scatter:
    the post-water composite added almost no warm haze, the whole sky was bluer and the sun's surroundings brighter. Found with the
    post-water composite's debug views (medium luminance and fog volumes near zero in Vulkan) and a ladder through the fog's passes
    (equal with `CS_ORG_FOG_DEBUG=8`, no history). BasicRHI now keeps the depth (`fix/vulkan-3d-depth`). `sun-glare` "sun" rings
    (15-40 / 40-80 / 80-150 / 150-250 px): native Vulkan 180.1 / 159.1 / 142.0 / 115.6 before (1203-1201 `vs-base`), 173.6 / 153.6 /
    137.0 / 112.7 after (1203-1326 `vs-fix1`); guest 173.8 / 153.8 / 137.4 / 113.2 after; native D3D12 173.5 / 153.5 / 136.9 /
    112.6 and d3d11 173.4 / 153.4 / 136.6 / 112.4 (`vs-base`). Every shot and the sky colour match D3D12 within 0.7.
-   **Native Skylighting probes read open sky, so native water by walls and covered areas were brighter than guest.** Fixed
    2026-12-03 (lead skyconst, `plans/skyconst.md`; the transpose of the occlusion projection was fixed before by watergap2). Every
    frame DCLF's occlusion view re-imported its target from the engine's depth target 10. Guest puts Skylighting's map there, but
    native never does, so in native DCLF drew the sky map into the engine's precipitation map (the precipitation mask's target),
    and the probes read an empty map. DCLF now imports each map's own target (`ShadowEngine::ImportOcclusionTarget`). A probe
    payload (map empty / occluded / visible per probe) read empty at every probe in native and now shows content as in guest
    (`skyconst-*-sc-cat`, `sc-cat-fixed`). `river-match` (`*-sc-final`): the water by the mill wall 125.8 -> 111.0 (D3D11 113.5,
    guest 112.9), the water under the bridge 91.9 -> 82.0 (guest 81.6), under the bridge 109.8 -> 112.1 (guest 112.9); native
    D3D12 the same. Guest and D3D11 unchanged. Watergap2's reading that the Prepass step committed the non-world skylighting block
    was wrong: the commit at the Prepass tap holds the in-world block (AccumulateOcclusion 1; 0 only on zenith frames, as in
    guest). Native rain occlusion (the precipitation mask) no longer shares its target with the sky map; not checked in rain.

-   **Guest drew no sun glare.** Fixed 2026-12-03 (lead guestglare, `plans/guestglare.md`). The engine drew the glare in its
    post-resolve's last RenderBatches (0x5C006072, AE 106584 +0x605), and in graph mode the engine's context drops every engine
    draw, so guest showed the disc without the halo. No sky claim withheld it. Guest now builds the glare's draw from the pass the
    engine registered (its cull turned the billboard) at that call, takes the pass out so the engine's call draws nothing, and the
    `cs.sky.glare` client draws it at EngineDraws, the same client native uses. The engine reaches that call in third person after
    the world's blended draws, and again when first person submits the glare's node, so guest draws it once in each case, as
    D3D11 does. `sun-glare` "sun" rings (15-40 / 40-80 / 80-150 / 150-250 px): guest 180.5 / 159.6 / 142.5 / 116.1 and 180.0 /
    158.9 / 141.7 / 115.3 (1203-1134 `gg-fix1`, 1203-1137 `gg-fix2`), before 177.5 / 147.9 / 119.2 / 93.3 (guestload's runs);
    native Vulkan 180.0 / 159.0 / 141.9 / 115.4 (1203-1137 `gg-nvk`), native D3D12 173.5 / 153.5 / 136.8 / 112.6 (1203-1139
    `gg-nd12`), d3d11 174.3 / 154.2 / 137.8 / 113.7 and 174.1 / 154.0 / 137.6 / 113.5 (`gg-d3d11`, `gg-d3d11b`). Guest matches
    native Vulkan within 0.3. Both Vulkan modes stay about 5 brighter around the sun than d3d11 and native D3D12 while the "away"
    shot matches, so it is a Vulkan-wide difference near the sun, not guest's (fixed since:
    "Vulkan sun region brighter" above). Native is unchanged: its rings equal sunglare's `sg-final`.

-   **A refraction toggle's first "on" drew the skin opaque for several seconds.** Fixed 2026-12-03 (lead refrtoggle,
    `plans/refrtoggle.md`). The "pink, untextured" parts were the bare skin under the helmet and armour: each part kept its
    opaque binding until its own refraction key built, and the armour's keys built first, so the armour turned invisible while
    the skin still drew. A reference's parts now switch to refraction together: a ready part stays staged while another part
    with the same `moveKey` waits, up to 600 frames. New test switch `CS_DCLF_COLD_REFRACTION_MS` (`dclf.cold_refraction_ms`)
    leaves refraction keys out of the startup step and builds them late, since a warm pipeline manifest hides the defect.
    Before: `on2` showed a bald opaque head alone (`*-rt-nvk-cold3`). After, cold at 8 s: `on1` shows the whole player as it
    was, `on1late` and `on2` invisible, in native Vulkan, guest and native D3D12 (`*-rt-nvk-fix2`, `*-rt-guest-cold`,
    `*-rt-d12-cold`); warm, `on1` matches `on1late` and D3D11 in all modes (`*-rt-nvk-warm`, `*-rt-guest-warm`,
    `*-rt-d12-warm`, `*-rt-d3d11b`). Left: a cold toggle still waits for the keys' Lighting pipelines, which refraction never
    draws; not requiring them would remove the wait.
-   **NPC self-shadowing flickering in the many-NPC scene (focus shadows).** Fixed 2026-12-03 (lead crowdshadow,
    `plans/crowdshadow.md`). Native's actor pre-cull (S6) read NPC root bounds live while the simulation lane rebuilt them, saw
    radius 0 mid-update, and marked actors in view kNotVisible for one update. The engine's focus target loop skips those, so an
    NPC left the focus targets for a frame and took the cascades (its hair's shadow on its back gone for a frame). The pre-cull
    now tests the union of the geometry bounds of each actor's published record. New config `crowd-focus` (80 bandits, bursts
    with Focus Shadows on and off): before, spikes 16-32 on NPC bodies and 18-67 one-frame target flips a run (`*-cf-nvk3`,
    `*-cf-nvk4`, also with `cs.motion_interp=false`); after, bursts under 2 and flips only while the bandits spawn
    (`*-cf-fix1`, `*-cf-fix2`, `*-cf-final`, `*-cf-final-noint`). Guest never flickered (`*-cf-guest`). Not yet looked at by the
    user. S7 reads animated references' live bounds the same way, but they never read torn (lead animvis, see "Accepted
    differences").

-   **Native's grey world after a freezing menu.** Fixed 2026-12-02 (lead menuflash2, `plans/menuflash2.md`). The frame that
    captures a freezing menu's background draws the world, but its snapshot had no depth shift block, so its main pass posted the
    unshifted depth range [0, 1] to DCLF's colour shape while the Z-prepass kept [0, 0.999998]. Until a revision adopted the
    colour shape again (2-20 frames), the colour epoch's EQUAL test failed everywhere and kMAIN's clear colour showed where
    DCLF's opaque objects are. A freezing menu's snapshots now take the block. `native-vulkan` and `native-d3d12`
    `menu-scenes` and `menu-console-journal` pass (runs `*-mf2-ms`, `*-fix2`); DCLF warns when the two ranges differ.
-   **Actor shader effects' particle glow, and native's world membranes (graph modes).** Confirmed 2026-12-01 (lead particles2,
    `plans/particles.md`). Detect Life's and a fire hit's glow is the effect's particle shader geometry, which graph modes dropped
    at `DrawParticleShaderTriShape`. Guest now latches those draws into the precipitation client; native draws them from the frame
    ticket (`TicketPart::EffectParticles`) after the blended draw. Native's world membranes are drawn from the game half's copy
    (`TicketPart::WorldMembranes`), and `CS_DCLF_WORLD_MEMBRANES` is on by default. The `membranes` shots' flames and blue glow
    match D3D11 in guest, native-vulkan and native-d3d12 (q5-guest, q4-nvk, q5-d3d12 against mm2-d3d11-mem); the detector's
    render-half game-mutated reads stay 0 (q4-nvk). Left: the first draw of a new particle technique can go to the engine (and be
    dropped) while its program builds, for a frame.

-   **Newly loaded objects drawn opaque, then vanishing, then fading in (fade seeds, `kFadeSeedsRegister`).** Confirmed 2026-12-01
    with `forest-walk` (Riverwood's water wheel, then judder-walk's run west through the pines at speed 300, three 120-frame
    bursts). Guest and native-vulkan bursts in motion score like d3d11's (walk1/walk2: 777/1256 flickering tiles in guest,
    867/1134 in native, 935/1288 in d3d11; the worst spikes are branches passing the camera), and no tree shows an opaque frame
    before its fade (runs `1201-030421-confirm-guest-forest-walk-forest2-guest`, `1201-030138-confirm-native-vulkan-forest-walk-forest2-native`,
    `1201-030107-confirm-d3d11-forest-walk-forest2-d3d11`).
-   **Stood-in animated references that never fade froze (kAccumulated written from DCLF's visibility).** Confirmed 2026-12-01:
    Riverwood's water wheel turns through the `forest-walk` wheel burst in guest and native-vulkan as in d3d11, and the new
    report clause "stood-in roots with controllers N set, M cleared (names)" on the accumulated writes line shows DCLF writing
    the bit on animated stood-in roots (`FarmhouseWindMillFan`, banners, doors, critters).
-   **DynDOLOD-style LOD shapes without the LOD flags were drawn by nobody.** `Eligibility::Static` took a `BSSubIndexTriShape`
    only with `kLODObjects | kHDLODObjects`, so tree LOD and passthru shapes in object LOD blocks were `NotTriShape`, and DCLF owns
    the LOD root in guest and native. Shown 2026-12-01 with Oculory's object LOD for Tamriel (MO2 mod `Oculory LOD (CS lab)`,
    lab runs only through `game.mods_on`; its blocks carry `objTreepassthru` and `objpassthru` shapes) in `lod-view`: d3d11 shows
    the valley's tree LOD, guest and native-vulkan showed none, and guest logged 702,900 lit passes drawn by nobody every 300
    frames. **Fix:** `Api::GeometryTypeContribution::rootClass`. Features/Lod names the LOD root, and a sub-index shape whose
    category node is that root is taken without the flags; it draws with its own technique, never casts or occludes, and stays
    out of the water reflection (which the engine draws with the LOD techniques only). After it guest and native-vulkan match
    d3d11, the scene report counts about 5,500 such records, and the nobody count is left with two short windows at the teleport
    (runs `1201-025038-confirm-guest-lod-view-lod-guest-after`, `...-native-vulkan-lod-view-lod-native-after`; before:
    `1201-023458-...-lod-guest-before`, `1201-023700-...-lod-native-before`; reference `1201-023940-confirm-d3d11-lod-view-lod-d3d11`).

## Visible lighting defects

-   **Statics have no room for a few frames after a load (`light data parity MISMATCH`, `DCLF room -1`).** The first report after
    each load into Dragonsreach or Bleak Falls Barrow has 400-3,000 draws with DCLF room -1 against the engine's room; the next
    report is clean. The keys are right (persistent parity's ancestor key check: 0 stale). The cause is the map's latency: DCLF
    copies Light Limit Fix's room map at EarlyPrepass, before Light Limit Fix rebuilds it in Prepass, and the scene lane takes the
    copy on its next pass, so a room that gains a light reaches DCLF's draws one to three frames late. With room -1 a portal-strict
    light is not gated for those objects, so it can light them through walls for those frames. The same lag runs the other way
    when a room loses its last light (once, DCLF room 35 against the engine's -1). Light Limit Fix now keeps a room's number while
    a light reaches it (`LightLimitFix::UpdateLights`); it used to renumber every room whenever the lit set changed, which gated
    DCLF's objects as another room until the next map arrived. Runs `rooms` and `roomswalk` (cs-ab). **Next:** removing the
    remaining frames needs the room resolved on the GPU in the frame. Sized by lead loadframes (`plans/loadframes.md`, section 2)
    and not built: the record word becomes a stable key slot given by core at the join for every room or portal node (freed at
    detach), and a slot -> Light Limit Fix index table is filled on the render thread after Light Limit Fix's Prepass and bound
    before the colour passes (a new late frame-value table in guest, native Vulkan and native D3D12). `LightLimitFix.hlsli`'s DCLF
    `RoomIndexOf()` reads through it, and the CPU parity readers resolve through it too. That touches core's ancestor values (26
    files), the three graph modes and five shader families: several hundred lines and a validation pass in every mode, for the
    1-3 frames after each interior load.

## Open crashes

-   **A freed child detached during cell streaming.** It happens intermittently, 70-100 s into motion runs (`CS_DCLF_TEST_MOVE`,
    cells streaming). It is an access violation on an engine job thread with this stack: `DCLF::DetachChild2At<0>::thunk+0x65`,
    then the engine's detach (`SkyrimSE+0xd1d32e`), whose `call qword ptr [rax+1B8h]` goes through the child's vtable. The vtable
    reads as float data (`3f8000003f800000`), so the child is already freed when the thunk's original call runs. Reruns of the same
    build do not crash. Two dumps are kept in the scratch folder (`refactor2/v3-motion.dmp`, `refactor2/fdt2-motion.dmp`). **Next:**
    check whether DCLF releases a reference to a child that the engine detaches later (engine references are released only through
    `EngineReleases` at Present), and whether the thunk reads the child after the original call. The thunk itself only notes the
    detach and passes the child through, so the caller held a dangling pointer. **Not reproduced** in 120 s motion parity runs on
    the tree-forest route (vp11-vp13, 2026-10-22): set aside until it recurs.
-   **Vertex-stage faults at load.** Device losses a few seconds after a load (or at the main menu, DCLF idle), each Aftermath
    "Shader Instruction Error" at PC 0 of `vertex_01`, a 5 KB vertex shader with hash `0xfb2df49047e00dfa`, 84 warps active. The
    same hash appears in every dump since 2026-10-20 (02:58, 19:58, 20:00 and 21:50 on 10-21), across builds, so it is one
    shader. They are not tied to a switch: the three at 19:58-20:00 had `CS_DCLF_PERSISTENT_PARITY` with `CS_DCLF_TREE_LOD_AUDIT`
    (the audit is CPU-only), the 21:50 one persistent parity alone. The runner retries a launch that never reaches gameplay, which
    hid them: 7 of about 250 launches retried, not all with a dump. No shader debug info was written, so the shader is unnamed.
    One loss with this signature was the index pool's unfilled grown `pool-firsts`, now fixed. **Next:** a soak of launches with
    `DXVK_AFTERMATH_SHADER_DEBUG_INFO=1` (the decoder then maps the shader; `extern/dxvk`'s adapter warns that the heavier
    diagnostics configuration itself produced load-time faults on this driver, so add the flags one at a time).
    **Shelved:** not reproduced on 2026-11-06 in 11 launches with two loads each (`vsoak.env`: shader debug info, 5 launches;
    `vsoak-errors.env`: with shader error reporting too, under which the faults came most often, 6 launches). Pick it up on a repeat,
    with `vsoak-errors.env`.
-   **Native-vulkan device loss at the first world frame: an invalid GPU write to a page no live buffer holds.** Seen once,
    2026-12-02, run `1202-092143-snapevent3-native-vulkan-crowd-anim-ca-free2` (`CS_SIM_SNAPSHOT=free`, 35.8 s, at the
    `held-frame` milestone, frame 769, before any lane step). `VK_EXT_device_fault`: invalid write at `0x23f6dce000`, a page
    between two live owned buffers (0xc3910 bytes past one of 240 bytes, 0x3c800 before one of 17,916 bytes); no descriptor heap
    holds it. The queue's last checkpoints: `command list end` and `copy Engine::kPLAYER_FACEGEN_TINT to Native::Texture2D`.
    Not the vertex-stage entry above (that one is DXVK with an Aftermath instruction error). The same build passed the config
    before and after. Pick it up on a repeat.
-   **Use-after-free in actor teardown on a save load.** It happened when a save was loaded after going through a door. A job
    thread in `Actor::Predestroy` -> `FUN_140720830` (middle-high process data, `+0x278`) -> `FUN_14021ca60`/`FUN_14021d140`
    destroyed a pool entry's object (keyed by a `BSLightingShaderProperty`) that was already freed. DCLF holds property and
    material references, but nothing ties the crash to them yet. **Next:** reproduce with `CS_DCLF_RELEASE_GUARD=1`, and with DCLF
    off.
    **A second form, 2026-10-22 (run ex1, 75 s into a motion parity run out of Riverwood):** an actor's skin destroyed on the main
    thread under `Main::Update`: `BSDismemberSkinInstance::~NiRefObject` (`0x140d32470`) -> `NiSkinPartition::~NiRefObject`
    (`0x140d44640`) -> `FUN_140e46810` (its buffers' release) -> Engine Fixes' allocator, an atomic write through a null pointer
    (`xchg [rsi+10h]`, rsi 0). Run wr4's corrupt-heap crash (below, "probably unrelated") was also under an actor's geometry
    (a face morph blend). If DCLF keeps a skin partition's buffers or the partition past the engine's release (Features/Skins), this is
    where it would show. Dump: `ex1-skin-teardown.dmp` (session scratch folder).
-   **A hang 27 s into a motion parity run, after the shadow epoch's builds became one dispatch.** It happened once, on 2026-10-21,
    in the first run of the multi-view shadow build. That build is `ShadowViews` in `BuildDrawsCS.hlsl`: its view table is published
    by `org::PreparedTablePublisher`, `cs.dclf.shadow.build-views`. The log stops with ordinary report lines, about a second after
    the table was published at 4, then 8, then 28 rows. The game then stayed alive until the run's timeout. There was no device loss
    and no Aftermath dump, so it was a wait that never completed: a CPU deadlock, or a submission waiting on a signal that never came.
    The rerun did not hang: 87 s, with the 28-row table published 32 times. **Next:** if it recurs, the scratch folder's
    `hangwatch.sh` writes a full dump when the log stalls for 15 s. Read the threads' stacks with cdb. Suspects are the publisher's
    mutex during preparation, and a kept shadow recording whose table was republished.

-   **A null list in a geometry's render setup, `SkyrimSE+0x14fceb4`.** Once, on 2026-10-22, 85 s into a 120 s motion parity run
    (vp15, frame 10818), on the render thread: `Main::RenderPlayerView` -> `FUN_1414a1540` -> `BSGeometry::sub` (0x1414a2fc0), which
    passes `*(x + 0x70)` (null) to `FUN_1414fcea0`, which reads `[rcx+18h]`. A build's deploy into the MO2 mod folder overlapped the
    run (it finished 90 s after the crash), so the run is suspect. The dump is kept as `vp15.dmp` in the session scratch folder.
    **Next:** watch for a repeat in runs with no deploy during them.
-   **ORG stops frame production during a cell load: "Previous synchronous admission has not terminated".** It has happened twice
    on 2026-10-28, both times right after `coc Whiterun` on the VRAM retention tour, with an exterior cell load in progress and
    on-demand shadow and effect pipelines being built. The first time was run 18 at 15:29, before the scene lifetime changes; the
    second was run p1on5 at 21:01, with the release ring.
    1. The scene revision's Z-prepass epoch recording fails with `Previous synchronous admission has not terminated`.
    2. The colour, shadow and forward epochs then fail with `Frame production has stopped`.
    3. ORG disables the render graph ("Async epochs failed").
    4. DCLF ends on its fatal check: "frame N is not covered by the snapshot it adopted ... DCLF does not hand drawing back to the
       engine once it draws".

    Other runs of the same route and build passed. Logs: `run18_cs.log` and `p1on5_cs.log`, both in the session
    scratch folder. Both came about a second after a rebuild into "interior cell, two-pass occlusion, CPU pipeline", at about
    12 fps, 100-250 ms after `cs.dclf.z.bucket-counts ... grown ... as graph work`.

    Not reproduced on 2026-11-06 (RTX 5080, about 120 fps): 17 interior/exterior changes (`tools/cs-ab/scenarios/cellflip.env`),
    and 36 changes and rebuilds with `CS_DCLF_TABLE_START=small`, 223 growths as graph work (`rebuildstress.env`). The error now
    names the pending admission: the thread that prepared it, whether at a ticket's submission or for an immediate execution, and
    how long ago (`SynchronousAdmission::PendingOwners`, extern/OpenRenderGraph). **Next:** on a repeat, compare that thread with
    the log's: the ORG host thread, the render thread, or DXVK's CS thread.

-   **NVIDIA's driver faults while a shadow view's pass begins.** Six identical crashes on 2026-11-01 between 21:07 and 23:08:
    `nvoglv64.dll+0xE5A9FD` (`mov r9d, [rax+0x1F0]`), called from `DCLF::Draws::ShadowViewPass::Record`
    (`ShadowEpochPasses.cpp:303` at the time, `commands.BeginPass(begins[i])`) under ORG's prepared-batch recording. The driver
    read a bad attachment: probably a shadow map view that was stale or freed when the pass began. Two more driver crashes on
    2026-11-05 at 05:04 (`nvoglv64.dll+0xF63D9`, a null read, 32 s after launch) have no stack. The shadow views' buffers and draw
    data were reworked on 2026-11-03, and none of the 47 runs since 2026-11-04 crashed. **Next:** on a repeat, check that each
    view's target is the one the frame's shadow maps hold (a rebuilt or resized shadow map between preparation and recording).
-   **D3D11 only, not chased: copy group fatal "group N waits for barrier round M while group K still waits for round L".**
    Seen twice by watergap2 (2026-12-03, between 10:35 and 11:00, stage dir3 at 60054c695): `d3d11+river-match` with Dynamic
    Cubemaps off (`wg2-nodc-d3d11`) and with Skylighting off (`wg2-nosl-d3d11`). Builds were saturating up to 13 of 16 CPUs then.
    The run folders are deleted, so N, M, K and L are unknown. The fatal is in `StartOrAwaitLocked` (`Snapshot/CopyGroup.cpp`).
    `State::awaiting` holds one group, so a second update group that has to wait for its render-safe barrier while an older one
    still waits is fatal. Ungated (with the simulation publication, the default) nothing waits for a group, so the next update's
    game half can open its group before the older group's barrier fires. Gated, the update's end waits for its group, so it cannot
    happen there. **Not reproduced** (copygroup, b20be9780, stage `copygroup`): six `d3d11+river-match` runs with
    `features.DynamicCubemaps=false` or `features.Skylighting=false` (Disable at Boot) all passed: two each alone, two in
    parallel, and two in parallel beside a 15-process below-normal CPU burner (up to 12.8 of 16 CPUs busy). In all six, every copy
    group started at once (0 at the barrier: in D3D11 the barrier fired before `Main::DrawFrame` in every update), so even one
    waiting group never happened. The user ruled D3D11-only issues out of scope (the D3D11 path will be removed). If it recurs or
    shows in guest or native, the likely fix is a queue of waiting groups that the barrier callback starts oldest first, keeping
    the fatal only when gated (`plans/copygroup.md`). **Seen again** (pswx, 2026-12-03 17:22, `1203-172239-pswx-d3d11-clouds-lightning-psw-b`,
    run folder kept): `d3d11+clouds-lightning`, 205 frames after world-ready, "group 242 waits for barrier round 209 while group
    240 still waits for round 207", with builds saturating the CPUs; the other 30 pswx runs passed.

### Crashes probably unrelated to DCLF

These crashes have no DCLF or Community Shaders frames on the stack and match known engine instability. They are recorded so
that a repeat is recognised. They are not chased unless one recurs with a DCLF or CS frame on the stack.

-   **A corrupt heap in Engine Fixes' tbbmalloc under a fast flight, with or without DCLF** (2026-11-06, `motionsoak.env`: `tcl`
    out of Whiterun at 24 units a frame for about 15,000 frames). The faults are in tbbmalloc's large-object cache
    (`getFromLLOCache`, `putToLLOCache`, `CacheBinFunctor`, `freeOwnObject`), or downstream of it on engine job threads: Havok under
    `MagicCaster::UpdateImpl` (`SkyrimSE+0xADE85B`) and the Papyrus VM. The flight crashed 2 of 4 runs with DCLF on, 3 of 4 with
    DCLF switched off from frame 1000 (`motionsoak-off.env`), 2 of 4 with texture streaming off (`CS_DCLF_TEX_STREAM=0`), and 3 of
    4 without the Skyrim Engine Telemetry plugin. One fault came while texture streaming read a file through
    `BSResourceNiBinaryStream`, but streaming off did not change the rate. This speed is past what the engine streams safely, so it
    is no test of DCLF's crashes. Hunt those at walking or riding speed (a few units a frame), where these faults should be rare.
-   **tbbmalloc read in an NPC's behaviour graph update** (uGridsToLoad 5, moving near Riverwood): `EXCEPTION_ACCESS_VIOLATION` in
    `rml::internal::MemoryPool::getFromLLOCache` (EngineFixes' tbbmalloc) under `BSSpeedSamplerModifier` / `hkbBehaviorGraph`
    "0_Master.hkb". This is a known engine bug.
-   **A combat group's null target array, `SkyrimSE+0x804396`** (three times: 2026-10-21 twice, 2026-10-22 once in run vp19 at frame
    7240, all under `CS_DCLF_TEST_MOVE` on the tree-forest route, about one run in ten there). `GarbageCollector::Add` ->
    `Actor::StopCombat` -> `FUN_140558500` -> `FUN_140804330`, which removes the actor from a combat group's targets
    (`+0x20` data, `+0x30` count): the count is non-zero and the data null (`cmp [r8+rcx*4], ebx`, r8 = 0). An engine job thread,
    no Community Shaders or DCLF frame; the route's wildlife enters combat as the player walks into the forest. Dumps:
    `vp1-804396.dmp`, `vp19-804396.dmp` (session scratch folder). Not chased; a run with DCLF off (`CS_DCLF_TEST_TOGGLE`) would
    settle it if it ever matters.
-   **A corrupt heap in Engine Fixes' allocator under a face morph blend** (once, 2026-10-22, run wr4 at frame 12400, walking out
    of Riverwood under `CS_DCLF_TEST_MOVE`): a write through a bad pointer (`rcx = 0xb5410000`) inside EngineFixes' allocator, from
    `MemoryManager::Allocate` in `FUN_140e47ef0` <- `FUN_140e24ef0` (it blends two geometries' morph data, `+0x130`) <-
    `Actor::sub` (`0x1402e8510`), an engine thread. No Community Shaders or DCLF frame, but the heap was already corrupt, so
    whoever corrupted it is unknown. Dump: `wr4-enginefixes-heap.dmp` (session scratch folder). **Next:** if it recurs, a run with
    page heap or DCLF off would separate the two.
-   **A null shape in a phantom's collision agent, `SkyrimSE+0xa8497f`** (once, 2026-10-23, run xalphathreshold, the Whiterun save
    turning in place, 40 s in): `call [r10+8]` with r10 0 in `FUN_140a847a0` <- `hkpSimpleShapePhantom` <- `hkpConvexListAgent` <-
    `MagicCaster::UpdateImpl`, a job thread. It came in the first runs with `SWF_HOOK_HAVOK_INIT`, whose handler only reads both
    nodes' bodies; four other runs with the hook did not crash. Log: `crash-2026-10-23-02-36-05.log` (session scratch folder).
    **Next:** on a repeat, a run without the hook's subscription.
-   **An access violation in a navmesh path build, `SkyrimSE+0x119A670` (AE 90350 +0x20)**, on a pathing thread. Four times:
    `1125-165824` p2-shadow, `1127-070619` s7-thread, `1128-175736` rel-stall (Havok split off) and `1202-025106` q-a2 (crowd-anim,
    `CS_HAVOK_SPLIT=async`; 8 later async runs were clean). No CS or DCLF frame on the stack. Collected, not chased; on a repeat
    with the split off and a dump, read what the path build dereferences.
-   **Havok null write in `FUN_140b660c0` at uGridsToLoad 21** (the Whiterun stress save under `CS_DCLF_TEST_MOVE`). Radius 21 is
    unstable on its own, so runs there are judged by the report lines written before the crash.

## Open hangs

-   **The first save load never finishes, with `set resync` flooding the log.** It happened once in about 35 launches, on 2026-11-02
    (run `clean1`, killed by the runner's 170 s timeout). The run's scripted VRAM snapshots were never written. Presents stayed at
    60 fps with no true frames, and dedicated VRAM held at 8,359 MiB. `CommitMembershipEvents` logged 6,276,331 lines, about 770 per
    scene frame (frame 8176 at the end). The lines sampled read `0 objects, scene not built: new tables or a change log the cursor
    cannot read on`. Four other runs of the same build loaded normally. The flood may be a symptom, and the cause is undetermined.
    The build includes the shadow slot sizing change, which that path does not touch, but one occurrence cannot clear it. **Next:**
    if it recurs, keep the log and take a dump with procdump to see what the load is waiting on, and why the set commits so many
    times a frame with no scene. That run wrote 900 MB of log, so the line is now capped at 8 per 600 scene frames, and the next line
    logged counts the ones skipped. `setStats.resyncs` still counts every resync. The line itself is a load's: while a load screen
    is up, each scene pass resets the slot tables (`BuildScenePhase`), which moves the tables' generation, so the next commit
    resyncs. So the flood says only that passes kept running through a load that never ended. Not reproduced since: about 105
    launches up to 2026-11-06 (70 of them that night) loaded normally. The test build notes now ask testers for a Task Manager dump
    of a hung game.
-   **Native D3D12: a GPU stall as the journal opened.** Once, on 2026-12-02 (run `1202-001724-menuflash-native-d3d12-mfcj-mfcj5`,
    a probe build of `plans/menuflash.md` after a console open and close): the render thread waited in
    `NativeState::PaceQueuedPresent` (`tl_timelineHostWait`) for 15.7 s right after `Journal Menu=show`, and the main thread waited
    in `RenderThread::GameFrame`. The D3D12 timeline report lists the direct queue's waits one value behind. Dump and stacks:
    `CommunityShaders-Hang-20261202-001823.dmp` and `.txt` in that run folder. Later runs of the same config passed. Not chased.

## Frames with DCLF's objects missing under standing claims

-   **Objects reach the drawn scene late (open; admission latency).** In graph modes the engine draws none of DCLF's classes, so
    an object is invisible until DCLF admits it. `CS_DCLF_STATS` reports it per object: `[DCLF] admission latency` counts, for
    every lit object the engine registered into the main views that nobody drew, the scene steps until the claims DCLF draws from
    held it, split by what it was at its first undrawn frame (not tracked yet, or waiting to join); `the slowest` names them.
    Measured 2026-11-23 (GTX 1070 Ti, guest and native, tours, Dragonsreach and the river routes):
    -   **Steady play:** 1 to 3 steps. That is the structure: an event pushed during a frame's update is walked by the pass that
        frame's inputs wake, published during its render, and adopted at the next `Renderer::Begin` (event to adoption p50 2
        frames, about 48 ms at 28 fps; commit to adoption p50 1 frame; snapshot builds about 0.5 ms plus 5 ms of recordings).
        Adopting mid-frame would break the frame revision, so this stays.
    -   **After a load:** 3 to 10 steps, for objects the engine's cull first reaches after the hold (29 Dragonsreach statics in
        one batch at 10 steps). NPC face parts used to take 40 to 130 steps: a face shape gets no record without its head's
        positions snapshot, and the morph stage that took them does not run while the hold pauses the game, then only for some
        heads a frame. The walk now takes a head's first snapshot itself (fixed 2026-11-23, `FaceSnapshots`, `by the walk N`).
    -   **Textures (fixed 2026-11-23):** the slowest report now names each object's waits ("frames on: material 232"). Sigrid
        (native Vulkan, river route) waited about 230 frames on her material: her textures' base windows queued 10 s on the two
        streaming workers behind 223 upgrade windows. The controller now keeps at most 8 upgrades in flight, so a base window
        waits at most about 0.6 s. Sigrid now joins in 10 to 18 frames.
    -   **Shader stages behind builds (fixed 2026-11-23):** a disk cache hit (the refraction stage, 6.7 s) queued behind every
        pipeline build on DCLF's build pump. Stages now run before queued builds: 55 to 89 ms.
    -   **Pipeline builds (open):** a load starts about 400 pipeline builds and the last wait up to 9 s (`[DCLF] build pump`
        lines). About 95% of a build is BasicRHI lowering SPIR-V for the descriptor-buffer and descriptor-sets models (Tracy:
        `RHI.Vulkan.LowerShaderModule`, about 10 ms a module in Dev-Fast's /Od). The driver call is 0.2 ms with the new on-disk
        pipeline cache (`Data/ShaderCache/v3/pipelines-*.bin`). Lowered modules are now reused within a run (about 80% reused),
        but about 1000 distinct modules a load are still lowered every launch. **Next:** persist lowered modules keyed by the
        pre-lowering hash, likely in the shader store (compressed, capped). The Vulkan pipeline cache file grows to about 290 MB.
        The Merchant still waits 14 frames on pipelines in the river route.
    -   **D3D12 shadow stages (open):** on native D3D12 the first shadow techniques' Utility stages still come back after about
        3 s from the disk cache, on the first world frame.
    -   **Land (open):** one 'Land' object, untracked (not pending), stays undrawn about 267 frames in the river route.

## Memory retention

-   **VRAM retention after leaving an exterior: about 0.9 GB outside DXVK left.** The 2.5 GB DCLF held after leaving an exterior
    (DXVK chunks defragmentation could not move, every import locked) was fixed on 2026-10-29 by pinless imports: on the short
    retention tour (save, `coc Whiterun`, `coc RiverwoodSleepingGiantInn`, `pcb`, 45 s in the inn) dedicated VRAM ends at
    10,997 MiB with DCLF against 11,308 MiB without. DXVK reports each move of a tracked import (`dxvkPollInteropRelocations`) and
    DCLF imports it again at frame start (`Core/Gpu/ImportRelocations`); `CS_ORG_PINNED_IMPORTS=1` restores the pinned path.
    Render targets, depth, storage and the Resources.cpp imports stay pinned.

    Still open:
    -   **Outside DXVK.** 2,167 MiB with DCLF on against 1,285 off (BasicRHI's allocator); process usage is 11,565 against
        11,367 MiB.
    -   **Imports that don't follow a move.** Grass, tree LOD and shared bindings keep their superseded imports. That is correct,
        because the old storage stays valid, but it holds the old storage, and its chunk, until they let go. Reported as "old
        storages held" in the "pinless imports" line and the alloc trace.
    -   **A release stall under stress only.** With `DXVK_ORG_RELOCATE_STRESS=64` (run pinstress2), publications 11136 and 11140
        kept their holders from 23:31 to the end, and engine references stopped releasing. VRAM was over budget and the frame rate
        was 12 fps. Not seen in the realistic runs; investigate if it shows up without stress.

## Payload and table defects

-   **A material row is keyed per material but packed per pair (latent).** `MainRows::materials[m]` is one row per material slot,
    packed against the pair's pipeline. Two shader permutations of one pass, or a `ModifyShaderLookup` that changed between them,
    could differ in their `PerMaterial` offsets. The row would then keep the last pair's packing, and `ResolvePair`'s
    `material.tables != blocks.tables` guard cannot fire. There is no evidence that it occurs. `Policy::CheckRowPacking` guards it
    (`<- ROW PACKING CONFLICT` in the `[DCLF] main pairs` line, under `CS_DCLF_PERSISTENT_PARITY` or `CS_DCLF_BUILD_PARITY`). If it
    fires: key rows per (material, packing).
-   **No readback check of the material row bytes.** BuildDraws parity checks the rows' addresses only. Nothing reads back a
    backing's material rows and compares them with the kept rows, which would catch a part that the four-part journal
    (`kMaterialRowParts`) failed to send. The extras have this check per backing; the rows do not. The texture transforms' frame
    copy of the animated rows (`animated-material-rows`, written by `TextureTransformsCS`) has no readback either; the same check
    would cover it.

## LOD gates

-   **A flipped incoming geometry missing from its flip's publication.** In one of four runs with `CS_DCLF_TEST_MOVE`
    and `CS_DCLF_SET_PARITY` set, `TakeDeltas`' check reported
    `1 flipped incoming geometries not claimed by the flip's own publication ... <- GATE HOLE (publication)`. If real, the incoming
    block is not drawn while the outgoing one is already hidden, for the frames that install that publication. Run vl1 (the validation
    layer on, so about 300 slow frames of gameplay after the load) reported 85 in its one window, right after the load: 96 releases
    there came before DCLF drew at all and 14 flips were deferred for an incoming record not yet published. The release-side check
    (the claims the releasing frame installed, the one that shows on screen) read 0 incoming not claimed of the 19 releases it
    checked. So the publication-side count includes flips whose incoming records a later publication claims before the release.
    **Next:** count publication holes apart for flips that were deferred, and judge by the release check.
-   **A hold's known effects.** During a hold, both terrain levels' LOD water registers, and a held block's segments are not
    updated. The map's hide-all is handled by flushing. These effects have not been measured visually.
-   **Tree Wind does not sway object-LOD trees in DCLF.** No longer blocked: the shapes are DCLF's since 2026-12-01 (see Fixed
    and confirmed in game). Decided design: a buffer owned by Tree
    Wind, read by device reference from record words 4-5, with the bend data built by background jobs under engine-read-window
    leases (plan: `dclf-tree-wind-object-lod.md`). **Improvement target:** that design copies vertices and computes bend data on
    the CPU. A better one would avoid the copies and the CPU work altogether (for example, derive the bend weights on the GPU from
    data DCLF already uploads), and the whole area should be revisited before or instead of building the copy path.

## Grass drawn by the engine on the first takeover after a load

The `grass draws` line counts the engine's grass draws (Grass Optimizations' draw hook) made while DCLF owns grass, and flags them
`<- GRASS DRAWN TWICE`. In every turn-only run on 1.7.104 (2026-10-24, runs grass2-grass7) the count is 0 in every window except
the first after the save loads: 180-360 engine grass draws (about 8 frames' worth, against 44 a frame while the engine owns grass)
between DCLF's first two frame starts with grass owned, while DCLF made one ready depth commit. They come from passes registered
before the decision (none reached the withholding unwithheld), so they look like renders DCLF's frame driver does not see during
the load's first frames. At most that one frame is drawn twice; mid-run takeovers and releases (`dclf:grass=0` / `=1`) are clean
both ways (no overlap, no hole). **Check:** a turn-only run's first `grass draws` line.

## Failing or flaky parity checks

-   **Tracked-set parity reports missed detaches (`dclf-parity`).** On native Vulkan it reports a missed detach of an arrow without
    any branch changes, and `rd`'s script-fade runs tripped it on a face overlay and a marker (2026-12-01, `plans/rd.md`). Not chased.
-   **Extras parity after `coc` teleports (`extras parity ... <- DIFFER`).** On the 1.6.1170 heavy save's teleport route (nine `coc`
    stops, `CS_DCLF_PERSISTENT_PARITY` + `CS_DCLF_SET_PARITY`), one or two report windows right after an exterior load find hundreds to
    thousands of objects whose completed extras row is 0 at component 11 where the engine's routines give a value (terrain and mountain
    pieces: `MountainTrim02:4`, `Block (1, 0)`; largest difference up to 262144). It happens with `CS_DCLF_SHRINK=off` too (tp7,
    2026-10-28), so the shrink policy is not its cause; the windows after it are clean. Not chased yet.
-   **Set parity: freed object slots stamped drawn by the GPU (`<- SET PARITY`).** In 3 of 8 moving full parity runs on the
    tree-forest route (vp3, vp6, vp7), always in two consecutive windows around frames 3360-3700 while cells stream in front of
    the player: 5-18 "depth without colour", 8-23 "colour without depth" and 14-62 "drawn outside the set" a window. Every sample
    is a slot with no geometry in the snapshot's tables (`'?'`, not bound, both builds `absent`), and the slots come in pairs
    (14988/14989, 15052/15053, 15116/15117). BuildDraws writes a visibility word only from an input's `objectIndex`, so the GPU's
    input list named slots the CPU's builds did not. The payload's tables are the snapshot's own (checked in vp7), so it is not a
    payload built from newer tables. If the GPU's inputs are stale (a region upload or journal gap), it draws freed objects'
    records for those frames. Since then (2026-10-22, 120 s runs vp11-vp18) it showed in 4 of 8 runs, now one slot a window at
    most, the same way. Established by TEMP parity-only diagnostics, since removed (ORG cleanup, 2026-11-20):
    -   no CPU list named the slot (neither segment's resident region nor input list);
    -   the installed publication's inputs backing, copied after the colour epoch with the words, did not hold it anywhere in
        its 16,384 entries (vp17, slot 174, frame 4997);
    -   the commit paired the payload with the publication made from its body (0 mismatches), the inputs backings' catch-ups
        matched the whole list (0 differ), and no segment committed a frame number twice (0 repeats in vp18).
    So the word was written with this frame's stamp from an input list that is not the installed publication's as copied.
    A per-segment writer record (`Resources::writers`, BuildDrawsCS's `RecordWriter`) was added next and did not reproduce in
    run wr4 (2026-10-22, about 12,400 frames walking out of Riverwood). The set parity's "drawn outside the set" line still
    reports the symptom. To dig further, restore the writer records from git history (before `refactor(dclf): drop set parity
    TEMP records`).
-   **Extras parity on terrain and object LOD after a load (`<- DIFFER`).** In run tog9 (2026-10-25, MO2 1.6.1170 heavy
    exterior, `CS_DCLF_PERSISTENT_PARITY`), the first two windows only: 97 of 1111 and 39 of 1391 objects, largest difference
    262144, first samples `Block (3, 0)` (component 2: completed -30720, reference -4710.4) and `objsnowHD-LargeRef`
    (component 7: completed 0, reference -49152); every later window 0. The first window ended before the run's first pipeline
    switch, so the CPU/GPU toggling there is not its cause. Not seen in v3-full on the same save. Seen again in run fix-full
    (2026-10-26, the 1.6.1170 heavy setup's grass save, turning, persistent and set parity): two windows, 57 of 591 and 167 of 701
    objects, first samples `objsnow` and `Alpha` (component 7). Not investigated.
-   **Build parity's decal check reads only the classes' decal sub-ranges.** With the plain decal buckets
    the decals go to the class plan's decal buckets, which `DrawnDecal` does not read, so the check reports
    every slot culled ("87 slots, 87 culled"). The colour and terrain draws' plain buckets were added to the comparison on 2026-10-22
    (it had compared nothing since the plain buckets came in). **Next:** read the decal buckets the same way.
-   **Accumulated parity on terrain and object LOD geometry (`<- ACCUMULATED DIFFER`).** In run vp10 (`CS_DCLF_ACCUMULATED_PARITY`
    with motion on the tree-forest route), every window: about 60-110 of 29,000 engine-culled-root geometries set by DCLF alone and
    80-180 by the engine alone, all `Land`, `obj`, `obj-LargeRef`, `objsnow` and `objsnowHD-LargeRef` (terrain blocks and object
    LOD), in runs of consecutive frames. Stood-in roots and the animation gate agree (`anim rate`: 0 differ). These geometries are
    not animated, so the bit only matters to whatever else reads `kAccumulated` on them. Not investigated.
-   **Capture parity mismatches under `CS_DCLF_CAPTURE_PARITY` with `CS_DCLF_PARITY_BOTH`**, in every window: 7-10k of about 340k draws a window
    (run cp1, tree-forest route: 0 material, 3-4k per-geometry, 0 technique). The observer leaves out what DCLF patches or keeps
    on purpose (IBLParams, `TexcoordOffset`, the technique's fog). What remains, by field:
    -   **Loaded terrain blocks drawn with another technique.** `Block (x, 0)` draws with DCLF's MTLandLODBlend (19) pipeline where
        the engine's pass is MTLand (8). This is permutation parity's `vertex 1B000000`, about 900 a window. It is a real
        normal-path difference, not yet chased.
    -   **Not attributed:** permutation parity's `pixel 800000` (about 7.5k draws) and `feature 1C0`, PerGeometry differences on
        facegen tint parts (PS 7) and TextureProj (VS 6), character light t11 on NPC armour (DCLF's frame view against the draw's,
        which the engine alternates), and draw parity's 0-15 differing draws a window.
    -   **Expected:** face capture parity differs on every reflection face draw, because face draws do not match the main rows.
-   **Frame values' texture transforms (parity): frame variables drift (`<- DIFFER`).** Seen in vp5 and vp6 (not vp1-vp4), 1-62 of
    about 14,000 entries in a window, all `frame variable` entries (an Effect material's FalloffData or BaseColor), by small amounts:
    `sent (1, 0.4443106, 0.81752133, 0)`, `now (1, 0.44422826, 0.8172912, 0)`. The check reads the buffer again at the producer's end,
    so a controller that writes a declared frame variable inside the window shows here: the same race as `<- MATERIAL PORT`'s
    FalloffData below. A frame's lag on an animated effect; not visible.
-   **Frame values' moved-only sampling: rows differ (`<- DIFFER`).** In vp1 9 of 1,257 rows (first `row of slot 12678
    ('leftarm:0', not due): sunEntry, lodFadeNode`); in vp2 and vp6 one row a window, always a small loose clutter item not due
    (`'CoinBagMid:1'`, `'Basket04:0'`) with `sunEntry, lodFadeNode` differing: likely an item moved (Havok) without a move event, whose
    sun entry and fade node the sampling kept. The sun entry only selects its shadow cull, so a frame's stale entry is not visible.
    The line after a differing check (`not due yet changed, by owner`) names them: on 1.7.104 (2026-10-23) `BloodyBone`, `skull`,
    `LeftFoot` (MovableStatic, Misc), 0.01-0.1 units, in 2 of 23 windows. (The far larger counts moving runs showed on SE and AE,
    80-85% of windows, were the near trees' update pass: fixed, TreeWalk.h.) The Havok node transforms behind most of them ran inside
    the window ("Animated cell object update", skyrim-engine-notes.md): its update now waits for the sampling (WindowWriters). What is
    left (2026-10-24, 1-6 roots in a window or two a run, and `<- DIFFER` of the rows against the engine in one window of 31) is the
    root's world bound alone (sun entry, fade node; no geometry's world changed), 0.02-0.04 units: a one-off settle, since a watch on
    the bound armed at the difference (`CS_DCLF_MIRROR_WATCH=moved`) saw no write in the next 600 frames. **Next:** a bound watch armed
    at the body part's capture (`Bloody*`, the arms and legs) to name the writer.

-   **Walk parity: the cooking spit's sun entry moves without an event.** `CS_DCLF_WALK_PARITY` reports 5 of about 113,900
    objects differing per interval, all of them the sun entry on `FireSptiCookingBase:17`, whose bounds drift by about 0.06
    units. A writer DCLF does not watch animates the node, so the delta walk keeps the old bound. The same gap on a larger animated
    object would cull it wrongly. **Next:** find the writer (a controller, or Havok) and add it to the events.
-   **Mirror parity under lane mode flags late or missed node fields with movement.** This is likely asynchronous timing rather than
    a missed writer, but it is not attributed. (The collision-body misses were `bhkWorld::InitHavok`'s, now hooked: see the
    validation doc's engine bugs.)
-   **Mirror parity: a node's current fade missed (`node current fade`, 0-2 a window).** Run h1 (2026-10-23, the Whiterun save,
    turning): animation objects an NPC holds (`AnimObjectSellPotion`, `AnimObjectBucket`, `Weapon  (00013986)`), currentFade a
    fade step apart (0.9876 against 0.988), captured on a loader thread. Likely the cull's per-frame fade step between the probe
    and the fade update's event; `CS_DCLF_MIRROR_WATCH=parity:current` can name the writer.
-   **Mirror parity: single hidden bits missed (`node hidden`, 0-1 a window).** Run h1: `SHIELD` once, and once a node with no
    reference (which the compatibility monitor counted as an offender). Not attributed: `missed:hidden` names the next writer.
-   **Not reproduced on the Whiterun save:** walk parity's cooking spit, the frame values' moved-only clutter rows and
    `<- FADE INPUT` were 0 there (walk, moved-only and fade parity clean); they need the tree-forest route's save, where
    `transform:` and `fade:` watches can name their writers.
-   **`<- FADE STATE`:** 1-3 roots in some interior logs, one fade step apart (`currentFade` 0.982-0.989 against the port's
    0.990-1). It appeared with the actor pre-cull change (FadeStateCS's frustum test for preprocessed roots). **Next:** check the
    port's key and the preprocessed roots' last visible frame.
-   **`<- FADE INPUT`:** an actor root's row fadeAmount is 0.9947 against the node's 1, steady over three windows. Either an
    `Actor::SetAlpha` write was missed by the events, or another writer sets fadeAmount. As a result, FadeStateCS steps amountFade
    toward 0.995.
-   **`<- MATERIAL PORT`:** one difference a window remains on an effect's FalloffData (VS variable 7) after the retake, from a
    controller write the retake missed.
-   **`<- UNPINNED FADE NODE`** fires for requests still in flight at the report. It should fire only for a request left
    unanswered across reports.
-   **Light candidates parity: a dependent with no geometry row (`<- CANDIDATES`).** Seen once (run coc1, 2026-10-22, turn-only
    with `coc WhiterunBanneredMare` at frame 600 and `coc WhiterunDragonsreach` at 1500), in the first run after loads stopped
    rescanning the tracked set. About 30 s after the return to Dragonsreach, one root's light entry (`0x1f862fff100`) listed a
    dependent that the light table holds no geometry row for. It stayed so at every check until the run ended (1 then 5 of 10
    checks a window). The table rewrites an entry only when its verdict or signature changes (`UpdateLightCandidates`). Before
    the change, every load rebuilt the tables from nothing. The run before the change was not repeated. Nothing else failed in
    that run, and the death-reload run (die3) showed no such failure.
-   **`<- COMMIT` at a run's first frames** (`set commit parity at frame 4: 48 slots differ ...`, waiting false kept, true now) and
    **`<- GATE COVERAGE`** (`2 outgoing still claimed` at a gate's release): intermittent, in 6 and 2 of 66 runs' logs (1.7.104,
    2026-10-23/24). Not attributed.
-   **Long-standing flags**, each seen in some runs: `<- CUT`, the PS25 `<- MATERIAL PORT` race and `<- FADE`. (NO CASCADES fired in
    every interior window, where the sun does not accumulate: it now counts exterior frames only. Not seen on the tree-forest route.)
-   **Seen once, watch for a repeat:** capture parity's "2 tracked but excluded" while NPCs crowded the view (the report now breaks
    these down by their verdict; an `eligible` entry there is a verdict DCLF kept stale). In another run, every world particle
    system froze for one window ("newly frozen" in the particles line) right after a live `dclf:first person=1` toggle.

## Unattributed visual defect: flickering fog-coloured bands in first person

The user reported full-width horizontal bands of broken geometry, flickering all over the screen, at the Riverwood river view in
first person with billboards and first person on. The bands went away with first person off and with billboards off, but also on
other actions (equipping a sword, going to third person), so billboards are not established as the cause. The billboard observer
found no leaf turned differently from the engine. It has not appeared since. **Next time:** bisect toggle by toggle in first
person, empty-handed (first person, billboards, particles, effects), and read the bad draw's vertex inputs
(`CS_DCLF_TARGET_PROBE` or a GPU capture).

## Light Limit Fix's local shadow cache is off while DCLF is loaded

Upstream's cache (`LightLimitFix::EnableLocalShadows`, default off) rotates which shadow-casting lights the engine renders each
frame. It vetoes lights through its `BSShadowParabolicLight` / `BSShadowFrustumLight` `UpdateCamera` hooks
(`FilterLocalShadowCaster`, armed by its `CalculateActiveShadowCasterLights` detour). It also copies the maps the engine just
rendered into its cache at `EarlyPrepass`.

DCLF's light selection (`Features/LocalLights/LightSelection.cpp`) is a port of `CalculateActiveShadowCasterLights`. Its
`Visible()` reimplements `UpdateCamera`'s test instead of calling it, and runs after the engine's call returns, by which time
the cache's veto is disarmed. With the cache on, DCLF would draw the shadow maps of the lights it selects and the cache would copy
and assign slices for the lights it chose, so the two would pick different lights.

Until one of these is done, `LightLimitFix::LocalShadowsBlockedByDCLF()` keeps the cache's hooks uninstalled whenever DCLF is
loaded, and the menu explains why:
- DCLF takes the engine's actual selection instead of re-deriving it;
- DCLF's port consults the cache's filter, through an Integrations extension;
- the cache gets a DCLF-aware view of which slices were drawn.

The cache's per-light `LocalShadow` flag, its `FirstPerson` / `WorldEyePosition` StrictLightData words and its
`LocalShadowData` buffer are untested under DCLF. DCLF's own StrictLightData supplies only `RoomIndex` and `ShadowBitMask`.

## Shadow lights past the light mask's 32 are culled whole by the engine

A frame's shadow-casting point and spot lights are numbered as their `Accumulate` runs (`LocalLightCull`'s `TakeOrdinal`). DCLF
tracks a light's bits in a 32-bit mask, so a light past the 32nd gets no ordinal: no empty cull, no engine-only subset, and the
engine culls the whole scene for it (`WholeCull::Reason::PointPastMask` / `SpotPastMask`, counted in the primary cull's
report as `<- WHOLE ENGINE CULL`). It is the last light case without coverage. None was counted in the 2026-11-08 runs (Riverwood,
Dragonsreach, Whiterun); the point lights' line counts them as "past the mask's 32", which only showed before DCLF ran.
**Next:** a scene with more than 32 shadow lights in one frame (heavily lit interiors, light mods); then either widen the mask
(the bits' consumers: `NoteMainRegistration`, `SphereBits`, the accumulators' light bit) or give such a light DCLF's views and
an empty cull without a bit of its own.

## Engine-only shadow casters cost the light culls about as much as a whole cull

Measured 2026-11-08 in Dragonsreach (Dev-Fast, two point and two spot lights), with every actor's skins left to the engine
(`dclf:skin partitions=0`). Point lights' `Accumulate` was 42-47 ms per 600 calls with the engine-only subset, 45-54 with the
whole engine cull, under 1 with empty culls; spot lights 37-45, 36-46 and under 1. The subset walk itself is cheap; nearly all
of it is the engine registering the engine-only casters into each light. In normal play no caster was engine-only in those
scenes, so the cost only appears where something is: a skin over DCLF's limits, a buffer DXVK cannot import, or another lasting
refusal (`Eligibility::EngineCasterReason`). **Next:** find which shapes are engine-only in users' load orders (the log's first
16 `'...' stays the engine's (<reason>, ...)` lines, and `skin shape left to the engine` for skins), and fix the reason DCLF
refuses each, so they join instead of being registered by the engine every frame.

## Outside DCLF

-   **Light Limit Fix's lights visualisation replaced the user's Shader Defines** (lead llfdefines, `plans/llfdefines.md`; found by
    coldcompile). The toggle called `SetDefines("LLFDEBUG")` / `SetDefines("")`, so switching it on and off lost the user's
    defines. Fixed on `fix/llf-debug-defines`: LLF adds or removes only its own define through `State::SetFeatureDefine`, merged
    after the user's in `GetDefines()`; the setting's text is never changed. The switch moved to `LightLimitFix::Reset`, so
    presets, loaded settings and setting steps reach it too. `llf-vis-defines` (1203-154530 d3d11, 1203-154654 native Vulkan,
    1203-154839 guest): the compiled defines go `CS_USER_DEFINE=1`, `CS_USER_DEFINE=1;LLFDEBUG`, `CS_USER_DEFINE=1`, and
    d3d11 draws the visualisation. The graph modes' gap (DCLF's and ORG's programs kept the defines they were built with) is
    fixed on `fix/graph-defines-rebuild` (lead defrebuild, `plans/defrebuild.md`): a defines revision in `State` reloads the live
    pipelines of the files that name a changed define off the render thread, and ORG programs refresh their State defines at
    every stage request. Native Vulkan (1203-170702), native D3D12 (1203-173924) and guest (1203-174550) draw the visualisation and go back to normal.
    **Left:** the first change compiles every registered DCLF Lighting pipeline cold before any of it shows (1605 pipelines:
    104-506 s here, with other builds on the CPUs); the way back is 7-16 s from the store. Shortening it means
    rebuilding fewer keys or publishing part of a reload: a user decision. The graph modes' visualisation is darker than d3d11's.
-   **SE 1.5.97: legacy FullScreenBlur adapters are not installed.** Every SE 1.5.97 run logs "Legacy FullScreenBlur stage-count
    opcode contexts do not match the verified 1.5.97/1.6.1170 sequences" and installs no blur adapters, with or without DCLF.
    **Next:** compare the opcode contexts against the SE executable.

-   **Plain D3D11: the engine creating its render targets a second time is not survivable with DCLF on.** When a monitor turns off
    and leaves the desktop, Windows shrinks the borderless window, and the engine calls `BSShaderRenderTargets::Create` again (not
    `InitD3D`). With frame generation on, the game then crashed in the driver (`nvoglv64.dll+0E5A9FD`, null read) in
    `ShadowViewPass`'s `BeginPass`. With it off, it fell to 4-13 fps as `State::Setup` ran again and DXVK's device memory grew from
    5.9 to 11.3 GB. The likely cause of the crash is `ImportDepthTexture` keeping a raw image of a shadow map the engine destroyed;
    that is unproven. In plain D3D11 the window procedure refuses the resize (`WM_WINDOWPOSCHANGING`), so this path is no longer
    reached that way, and `[Hooks] the engine is creating its render targets again` in the log means something else reached it.
    Graph modes take the resize: a later set only records shapes and the set's declarations follow (`window-resize`, `window-grow`
    and `window-drag` cover the shrink and the growth in guest and native). **Next:** make the D3D11 path safe if that line appears.
-   **FSR-FG hung once at startup.** One of 7 runs presented nothing from the wrap on, with a forced focus change in the same second
    as the swapchain recreate. No stacks were taken. It may have been the deadlock fixed in DXVK's `D3D11Initializer` on 2026-11-02
    (the main thread waiting on its lock, held by a texture thread waiting on the GPU). Not reproduced on 2026-12-01 in 31 `fgboot`
    runs (guest and native Vulkan), 9 of them with the foreground taken within a second of the recreate
    ([fginn.md](plans/fginn.md)). **Next:** if it recurs, run `fgboot` in the foreground with `tools/cs-test/focusflip.py` beside
    it; the harness dumps the stacks of a stalled run.
-   **Frame generation after graph epochs: covered by the frame's order** (fginn, 2026-12-01). Its inputs are passes inside the UI
    stage's epoch in every graph mode. Guest's interpolation runs at present, after the separator the frame anchors run behind every
    late epoch and DXVK's presenter blit, which binds image descriptors. Native Vulkan's present follows graph lists on descriptor
    buffers, where its in-list upscalers are clean ([render-graph.md](render-graph.md), "Where it applies today"). The inn in
    motion (`fginn`, `fginn-dlss`) in guest and native Vulkan, 3 runs each with about 2,000 window grabs of the presented frames,
    showed no corruption. The workaround (`SeparateFromGraphEpochs`) stays for the upscaler outside the post stage. The hazard's
    cause is still unproven. It is resolved by one of these: Streamline without `VK_EXT_descriptor_heap`, the graph's last
    command buffer resetting the descriptor-heap state, a capture with a tool that supports descriptor heaps, or a standalone
    reproduction for NVIDIA.
-   **AMD: FidelityFX writes `rw_luma_history` with an Rgba8 storage format over an R16G16B16A16 view.** Seen 2026-11-06 under
    the validation layer (Radeon integrated GPU, FSR): `Undefined-Value-StorageImage-FormatMismatch-ImageView`. It is inside the
    pinned `amd_fidelityfx_vk.dll`, so not ours to change. **Next:** check a newer FidelityFX runtime.
-   **AMD: the main target sampled in COLOR_ATTACHMENT_OPTIMAL for a few frames at the first graph build.** On 2026-11-06 (Radeon
    integrated GPU, driver 2.0.353, no duplicate limit), ten `VUID-vkCmdDraw-None-09600` on `kMAIN` all came in the window of the
    first graph build after the save loaded, then none in five minutes, including an interior change and its rebuild. It is the
    import's window: DXVK moves the main target into its attachment layout before `LockImage` pins it to GENERAL.
    Since 2026-11-08 the runtime opts in to resting layouts and nothing is pinned, so this window may be gone; it has not been
    re-run under the validation layer. **Next:** check with `amdval.env`, and pin at first description only if it remains under
    `CS_ORG_RESTING_LAYOUTS=0`.
-   **Physical Sky washes the scene out.** With Physical Sky on, a Whiterun exterior at noon is covered in a bright cream haze:
    distant terrain nearly gone, a flat pale sky, glowing silhouette edges. It happens in plain D3D11 mode, in the graph modes,
    and in upstream's own build (`a03587448`, 2.0.0-rc.1, checked by hand on 2026-11-19), so it is not from the sync or the ORG
    ports. **Cause (confirmed 2026-11-19):** Physical Sky's output is calibrated for a linear scene; with Linear Lighting off
    (Post Processing in Vanilla mode) its sky radiance, aerial perspective and 10 lux sun land in the gamma buffer unscaled. With
    Linear Lighting on, plain D3D11 looks normal. A candidate fix that turns Physical Sky off without Linear Lighting is on
    `fix/physsky-washout` (`2e0fdec49`), not merged. **Next:** waiting on the feature author on whether the combination is meant
    to work; left alone until then.
-   **BasicRHI's `frontCCW` under Vulkan.** `frontCCW` has D3D's meaning on both backends. SARP and BasicRenderer set it true for
    glTF content. Their D3D12 behaviour is unchanged, but they have not been run under Vulkan since the mapping changed.

## Graph-mode port gaps

Known gaps in the ORG ports of Community Shaders features, from the 2026-11-18 hard ports.

-   **Native frames during a window size change with an SDK upscaler are not upsampled.** In `tabout-drag` (native Vulkan and
    D3D12) the image stays at the render size in the top-left part with grey around; the HUD is at full size. The tonemap and the
    upsample are staged and made in those frames; with TAA, or in guest, the same drag is right. Likely the kFRAMEBUFFER versions
    the tonemap, the upsample's copy back and the present bind differ while the engine resizes every frame. A drag without a size
    change is right since lead dynresize. **Next:** log the kFRAMEBUFFER version and extent each of those passes binds in one
    size-change frame (`plans/dynresize.md`, "Left").
-   **A cold loading screen can lose its frame schedule.** With a cold shader store and a load that outlasts the intro movie, the
    UI stage's build after the targets are registered again is staged together with the post build, which compiles about 75
    ImageSpace programs one by one through `GetNow` at the graph's build ("Setup did not queue it"). That took 40 s in batch 16,
    and frame 167 of the loading screen had a kMAIN clear with no place in the schedule. Warm stores do not show it.
    **Next:** address with the shader precompile overhaul (queue the programs at Setup and compile them in parallel).
-   **Intermittent crash in DCLF's material capture during a load (guest).** `guest+resize` on build `2fcb06441` crashed at the
    loading screen (2026-11-19 12:12, `crash-2026-11-19-12-12-42.log`): the render thread executed `0x1ffff`, with
    `MaterialPort.cpp:68` (`Capture(*a_material, ...)`) under `SceneCapture.cpp:707` on the scanned stack. Two reruns passed. A
    guess, not proven: a material whose reference count is still above zero while it is being destroyed (its vtable already
    gone). **Next:** check the material's lifetime against the capture in `SceneCapture`, and catch it with a hang/crash dump.
-   **Native Vulkan: Physical Lens's ghosts and starburst lose the device on the RX 6600.** Seen in `cs.pp.physical-lens.request-plans`
    with frame generation off (step 6's lead, `native-vulkan+fg-fx`, 2026-11-19). The lens image mapping and Camera FX are fine.
    **Next:** reproduce with `DXVK_DEBUG=hang` and the RGD crash flow on Vulkan only.
-   **Physical Sky's dense clouds are 8-16 brighter on the graph (guest and native alike).** In `clouds-assets` (synthetic assets,
    2026-12-03, `plans/pswx.md`) the voxel cloud reads D3D11 154.6 against 171.2 / 171.4 / 171.0 and the local cloud deck 168.7
    against 176.1 / 176.2 / 177.0 (guest, native-vulkan, native-d3d12, `psw-d`); open sky and thin clouds match. The graph deck
    has less dark self-shadow. Cascade shadows, multiple scattering and ambient off do not close it (multiple scattering off widens
    the deck's gap to 14), so it is the single-scattered sunlight through dense cloud. The rest of Physical Sky's paths now have
    graph configs and match: lightning (`clouds-lightning`, a seeded strike at the same place in every mode, flash within 1-3),
    middle and cirrus layers (`clouds-layers`, sky within 0.5), local cloud maps (`clouds-assets`), clouds in water
    (`clouds-water`); storms matched in `storm-tamriel` (haze). **Next:** a one-frame GPU snapshot of the shadow volume and the
    voxel lighting cache, guest against D3D11, at `clouds-assets`' `voxel` shot.
-   **Guest's open water is about 4 brighter than D3D11 and native, with or without SSR** (leads ssrgap, guestwater;
    `plans/ssrgap.md`, `plans/guestwater.md`). On `river-match` with Dynamic Cubemaps' SSR off: guest 129.1-129.7, native Vulkan
    124.7-126.2 (three runs each, `gw-base*`), D3D11 126.1. **Cause narrowed to Skylighting's probe field:** with its minimum
    visibilities at 1 guest and native match (125.7 against 125.4, `gw-slvis`), and so does the low wall (107.9 against 108.0).
    The water draw's inputs, its pre-exposure, ISWaterBlend, the post-water composite and the post chain match, and so do
    Skylighting's constants as the water reads them. The gap sits where the water reflects the mill: guest's Skylighting specular
    visibility there is higher, so the reflection takes more of the sky cube (final water +7.6 in that band, within 2 below it).
    **Next:** compare the sky-direction occlusion map (not the zenith capture skyprobe checked) and the probe SH at the mill,
    guest against native. With upscaling off guest water still has about 8% more fine detail.
-   **Guest with Skylighting disabled at boot stayed on the loading screen** (`features.Skylighting=false`, one run, lead ripples,
    held-frame for 120 s). Not chased.
-   **A cold shader store makes boot slow with the clouds:** the 50 cloud programs compile before data-loaded, beyond the 120 s
    load limit on a first run. Warm per mode first.
-   **`ORG_FRAME_PLACEMENT=1`: the image goes wrong after a frame placement change.** In `native-vulkan+resize` (2026-11-22,
    build `23b46168e`), the `grid` shot after the ViewAtmosphere grid change (`nearPixelSize`, `middleSlices`) came out dark in
    one run (mean 45 against 94), green with coloured lens-flare sparkles in another, and correct in a third. Placement off is
    correct every time; the `fog`, `fsr` and `taa` shots match. Every running graph had placed from the same frame placement
    version by the shot, so it is not graphs on mixed versions. The likely mechanism is a one-frame glitch when the graphs
    switch to the new version, poisoning eye adaptation and lens flare, which then take seconds to recover. Suspects: the
    descriptor rewrite of a re-placed resource while frames are still in flight, or a reader of an engine target outside the
    graphs that follows its new image only at the frame's end (`Native::FollowGraphTextures`). The switch stays off by default.
    **Next:** register test switches (engine targets as placement candidates; forced new heaps at a version change), since
    cs-test refuses unregistered `--set env.X`, and repeat the run several times with each. Details:
    `plans/org-placement-relocation-log.md`, entry 35.
-   **Subsurface Scattering has no face rect on the graph: its passes run over the whole render area.** Upstream #3276 (sync
    batch 18) runs the SSS passes only over a padded screen rect around the faces drawn this frame. D3D11 builds the rect in
    the `BSLightingShader_SetupSkin` hook: each facegen pass adds its geometry's world bound to `SubsurfaceScattering::skinBounds`,
    and `GetDispatchRect` projects the spheres, padded by the blur reach, to the screen. Native and DCLF draw skin indirectly,
    so `SetupSkin` never fires for those faces. DCLF's colour commit only marks the frame `skinBounds.fullScreen`, and the ORG
    port (`ORGSubsurfaceScattering`) dispatches the whole area in every graph mode, guest included. The image is the same as
    D3D11's; only the saving is missing (user decision Q1, 2026-11-29).
    **Next:** DCLF publishes the world bounds of the facegen objects it drew this frame, from its node records, as a per-frame
    output. The ORG commit projects them with the snapshot's frame camera (`Snapshot::FrameCamera`, not `frameBufferCached`),
    with the same padding, and dispatches that rect with its origin in `PerFrameSSS.DispatchOrigin`. Worth doing only if SSS
    shows up in native GPU timings.
## Accepted differences

These differences from the engine are known, measured and left as they are. Each entry names what would remove it.

### Not a defect: animated references' live bounds in native's S7

**What.** Native's animated-reference visibility (S7, `DecideAnimatedVisibility` in `Snapshot/SideEffects.cpp`) tests each
animated root DCLF has no verdict for by its live world bound, like the actor pre-cull did before crowdshadow's fix. The worry was
the same torn read (radius 0 while the simulation lane rebuilds the bound), which would hold an animated object at the hidden rate
for an update.
**Checked** 2026-12-03 (lead animvis, `plans/animvis.md`) with a temporary trace of every S7 verdict against the root's previous
verdict and bound. River (`native-vulkan+river-flicker`, water wheel in view, still camera, run `1203-105104-*-av-trace1`):
1.02M reads, 0 at radius 0, 17 with the bound jumping more than 5% of its radius, 1,603 verdict changes, none of them with a zero
or jumped bound; changes only at the load and the scripted 90 degree turn. Whiterun tour (`native-vulkan+lane-tour`, run
`1203-105504-*-av-trace-tour`): 0.70M reads, 0 at radius 0, 52 jumped, 1,242 changes, none with a zero or jumped bound; the 35
one-update flips are one update of 35 roots at a camera switch. No change. If an S7 verdict ever needs the published bound, the
object family's index (key to geometries) and records (bound at `transform + 24`) give it.

### Not a defect: the sheathed war axe twitches for one update after a load

**What.** Bursts after a load (`loadframes`) spiked at 15-35 at the player's forearm and the "sword" at the hip, around snapshot
234-252, and only when two games loaded at once (texpop, loadframes).
**Checked** 2026-12-03 (lead armpose, `plans/armpose.md`). The part that moves is the war axe on the player's hip (`WarAxe:0`
under `Weapon (00013790)`); the arm and the scabbard beside it stay put. The engine puts it there: for one game update the axe's
world transform sits about 3.4 units off (the same offset in every run), and both the player's record and the live node hold that
value. It comes back every few seconds (native sampling job 224 or 226 after the load in every run, guest jobs 60 and 305).
D3D11 draws it too: 600-frame grid bursts spiked 20-40 at the same tiles (`*-armpose-d3d11-armpose-long-d11-600g`, `-d11-noic`
with ImprovedCameraSE off, `-d11-nophys` with CBPC and HDT-SMP off). The pairing only changes the rate: under two games the render
rate falls to the update rate, so the twitch shows in one or two frames, which the flicker score counts. Alone, two or three
renders a snapshot blend it over five frames (spike 4.3, `*-nv-alone`), and the 150-frame load burst often ended before it. The
frame values are drawn as sampled: a CPU mirror of every backing matched the drawn rows after every send in 12 runs. No change.
It would need the content (an animation or the skeleton's weapon node) to change.

### Not a defect: the tundra's flame-like red and yellow grass

**What.** In native bursts close to the camera (interp-sky's start), tall tundra grass stalks look like red and yellow flames.
**Checked** 2026-12-03 (lead grassfire, `plans/grassfire.md`). That is the grass's own diffuse texture, a red seed-head grass with
yellow speckles. D3D11, guest, native Vulkan and native D3D12 draw it alike (`grass-fire`, runs `*-dir3-*-grass-fire-gf-*`; the
interp-sky close-up `*-dir3-d3d11-interp-sky-gf-d3d11`). No change.

### Not a defect: texture transforms reaching an epoch before the Z-prepass

**What.** The entry said `cs.dclf.z.texture-transforms` runs first in the Z-prepass epoch, so an earlier epoch that reads the main
material rows (the reflection, Skylighting's occlusion) would draw the previous frame's `TexcoordOffset` and frame variables.
**Checked** 2026-12-03 (lead texxform, `plans/texxform.md`). No epoch before the Z-prepass reads the main rows, in any mode. The
reflection faces and first-person depth are hosted by `main.depth` after `texture-transforms.apply` (`Schedule/Frame.cpp`), in the
GPU-driven graph and the CPU pipeline's depth site alike. Skylighting's occlusion map is drawn in the shadow epoch, which reads the
shadow rows (`ShadowMaterialRow`), never the main rows or the frame copy. The `Reflection`, `SkyOcclusion` and `FirstPersonDepth`
segments have no epoch. `ResolveSchedule` fails the install unless the pass is in `main.depth` before `core.z.build-draws`. The
logged `[ORG] epoch order: 10,2,11,0,12,...` is the same in guest, native Vulkan and native D3D12 (runs
`1203-101528-dir3-guest-actor-blood-ab-guest`, `1203-101615-dir3-native-vulkan-actor-blood-ab-nvk`,
`1203-101207-dir3-native-d3d12-sun-glare-sg-nd12`): only the shadow view comes before the Z-prepass. Every main and view latch
takes the render's one copy (`PassAnimatedRows`), so the reflection draws the same blended values as the main view. The comments
naming `RefreshMaterialTransforms` were already gone. No change.
**Left.** Shadow rows take an alpha-tested caster's texture transform from the newest buffer at the shadow build, not blended to
presentation time. That is at most one lane step on an animated alpha-tested caster's shadow, and not visible.

### A root seen again is drawn for one frame with its old fade

**What.** The engine updates a fade root only when its cull reaches it (`BSFadeNode::OnVisible`). A root seen again after
more than a frame unseen is re-evaluated on that same frame, before the draw, and a root that should have faded out meanwhile
snaps out and is never drawn. `FadeStateCS` runs a frame ahead: builds read the previous frame's published states
(`FadeScene::FadeStatesRead`). So on the frame a stood-in root comes back into view, DCLF draws it with the state from when it
was last seen, and it disappears on the next frame.

**Measured** (teleport route with the camera turning). Over five 10-second reports, 2,126 roots were seen again with a fade
above 0, and 1,291 of them snapped out on that frame, each a one-frame draw under DCLF. At a fixed position, none snapped.

**Why it is accepted.** A root comes back into view when its bounding sphere first touches the frustum. The sphere encloses
the mesh with a margin, so on that frame the mesh itself has usually not reached the screen yet.

**What would remove it.** The depth build reading this frame's `FadeStateCS` output, ordered after the pass in the same epoch.
The snap out by distance is already applied: BuildDraws' first phase applies the fade-out distance test (`kObjectFadeTest`)
to every input whose root has no serviced `OnVisible`. That part has not been measured on the teleport route.

### Skylighting parity lags while roots start fading

**What.** The engine's reference render of an occlusion map (`CS_DCLF_SKYLIGHT_PARITY`) culls stood-in roots by their
nodes. The nodes carry the GPU's fade milestones only a few frames after the GPU state (the write-back's readback latency),
while DCLF's map reads the current state.

**Measured.** Every map was within 15 texels by more than 1/256, except in the first 17 s after a teleport, while the turning
camera brought newly loaded roots into view. There, a few maps differed by 2,500-19,000 texels, with DCLF always nearer.

**Why it is accepted.** The difference is the reference's latency, not DCLF's map. The engine's own readers of the nodes
(the tree LOD's crossfade) take the same few frames.

**What would remove it.** A parity check that skips roots whose milestone changed within the write-back's latency.

### Shading that changes during a frame is drawn from the next frame

**What.** An object's shading (MaterialData, EmitColor, SSRParams.w, Linear Lighting's emissive multiplier) comes from
FrameValues (`BindlessShading`, PS t121), sampled at the frame's start for the slots the walk named by their shading events.
The engine's own draw reads the property when it sets the draw up. So a value written after the frame's start reaches DCLF's
draws a frame later than the engine's:
-   **Vanilla post processing holds a cold load for the whole precompile (intended).** Lead vanillaload (2026-12-03):
    `native-vulkan+sun-glare` with "Post Processing Mode" = "Vanilla" never left the loading screen in the lab. No deadlock:
    Vanilla turns Linear Lighting off, which changes every shader's defines, so every shader is cold (cs-test keeps no cache
    from a killed run). DCLF's load hold then waits for the whole cold precompile: 143 s on native Vulkan, past the 120 s
    load limit, 101 s on D3D12. The user ruled that loads waiting on the shader compile after a settings change are intended,
    so the fix (precompile stages queued behind play's, the hold counting only play's queues; cold hold 143 s to 32 s) was
    not merged. In the lab, warm Vanilla per mode before timing a Vanilla config.

-   a controller on the animation job, which runs alongside the render thread (a candle's flickering emissive);
-   a cull's `GetRenderPasses`: the alpha it leaves on a non-member's property, and the LOD fades a held fade node keeps on the
    property. A member's LOD fades are the draw's own (LodFadeFrame).

**Measured** (the Riverwood bridge, the camera turning). About 25 of 40,000 slots per check changed after the frame's start,
and every one was named by an event for the next frame. Capture parity counts the affected draws on their own line
("shading changed since the frame's start sampled it").

**Why it is accepted.** It is the user's decision: a frame's delay on an animated emissive or fade is not visible, and it
keeps the render thread out of the shading.

**What would remove it.** Sampling the named slots again just before the colour epoch, on the pool, into the frame's shading
backing. That puts a pool job back on the colour epoch's critical path.

### Tree LOD instances the engine leaves hidden after `allVisible`

**What.** The terrain manager's node update (`FUN_140510730`) sets a tree LOD block's `allVisible` (`+0x82`) when the block
no longer needs per-instance hiding (its flags' bit 14 clear), then calls the block's update (`FUN_140503f70`). That update
refills only the groups whose `shaderPropertyUpToDate` (`+0x24`) is clear, and nothing cleared it. So the engine keeps
drawing the records it packed before: every instance that was hidden (scale 0) stays hidden, although `allVisible` says
every instance should show. DCLF draws by the intended rule: when the update finds `allVisible` set, DCLF repacks those
groups with every instance shown.

**Measured** (teleport route, three runs). 10-52 shapes differed in the reports after each load, and none once the camera
had stayed at one place.

**Why it is accepted.** The engine's records are stale, not intended: hiding is for instances whose full tree is loaded,
and `allVisible` is the block saying none are. If the engine's behaviour is visible, it shows as holes in the tree LOD where
full trees have since unloaded, which DCLF does not reproduce.

**What would remove it.** Nothing in DCLF, since the behaviour is the engine's. It has not been confirmed visible on screen. To investigate:
-   **Starting point.** `FUN_140510730` at the `allVisible = 1` write (the branch on the node flags' bit 14), and its call of
    `FUN_140503f70` (`0x1405108ff`). Find what bits 13 and 14 of the node's flags (`+0x40`) mean.
-   **Count it.** `CS_DCLF_PERSISTENT_PARITY`'s "tree LOD mirror" line, `shown by allVisible without a refill`, counts the
    shapes where DCLF and the engine differ. `CS_DCLF_TREE_LOD_AUDIT` counts instances by their reference's state.
-   **See it.** With DCLF's tree LOD off, teleport away from a forest and look back at it. An engine bug shows as gaps in the
    LOD forest where trees were loaded, lasting until the block is refilled for another reason. Then compare with DCLF's
    tree LOD on.
