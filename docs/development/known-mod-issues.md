# Known mod issues

Mods that behave differently because of CS's engine changes (native mode, the simulation lane, the job scheduler and the
like). Each entry says which modes are affected, what the player sees, the cause as far as it is known, and how to work
around it in tests. A few entries are mod issues that show without CS too; they say so at the top, and are listed so
flicker and pose hunts don't chase them.

## Improved Camera SE: collision bumpers lost at a load

- **Modes:** any. CS works around it in every mode (`src/Compat/ImprovedCamera.cpp`).
- **What the player sees without the workaround:** after some loads the player slides off ledges they should stand on, such as
  the edge of Riverwood's dock, until the next load.
- **Cause:**
  - Improved Camera's "Collision Bumpers" widen the player's character-controller shape. With the default profile offsets
    (45 forward, 15 back and to the sides), the shape becomes x ±0.471 and y -0.471 to 0.900 Havok units, against the
    engine's ±0.307. The wide shape reaches over a ledge's top face and stands on it. The narrow one only touches the
    edge's side and slides down.
  - `BodyBumper::Update` (RVA 0x24C60 in its PDB) widens each controller once, and knows a new controller only by its
    address. A load frees the player's controller and makes another. When the allocator hands out the same address again,
    the plugin takes the new controller for the old one and leaves its shape narrow.
  - Whether the address comes back depends on what else allocates during the load, so it differs by mode and by run.
- **Workaround:** CS keeps the player's last controllers referenced, so a new one always has a new address.
  [external-mod-requirements.md](external-mod-requirements.md#improved-camera-se) has the change that would replace it.

## Improved Camera SE: first-person body parts flicker in native

- **Modes:** native Vulkan and native D3D12. D3D11 and guest are fine.
- **What the player sees:** in first person, looking down at the body, the parts Improved Camera hides (the head and hair,
  the bow and quiver) show for one game update now and then.
- **Cause:**
  - Improved Camera hides those parts by setting their local scale to 0.001 from its hook on the call of `RenderShadowMaps`
    in `Main::Draw` (AE 36559 +0x2EC).
  - Native's game half calls the plugin's detour on that point, on the game thread, after the first-person shift and cull
    (`RenderScene.cpp`). DCLF confirms the shrink (its late poses) at the end of the game half. The bursts still count as many
    flickering tiles as when the detour ran on the render thread; which frames miss the shrink in this order is not traced.
- **Evidence:** cs-test config `fp-body-ic`. Native's bursts show the parts popping in (about 200 to 250 flickering tiles a
  burst); guest's show none.
- **Possible fixes, if it is taken up:** have the late poses read the plugin's intent rather than the live scale, or the
  view-mask API that `Api/LatePoses.h` stands in for.
- **Status:** not to be fixed for now (user, 2026-12-01).

## XPMSE: held weapons jump for one frame after a load (not caused by CS)

This one is not related to CS: plain D3D11 shows it the same way. It is listed so the next flicker hunt doesn't chase it.

- **Modes:** all, D3D11 included.
- **What the player sees:** a couple of seconds after a save loads, the weapon in the player's hand jumps and tilts for one
  frame, then returns. NPCs show it too as they load in (spawned bandits, guards). The scabbard can jump the same way.
- **Cause:**
  - XP32 Maximum Skeleton Special Extended (XPMSE) adds an ability to the player on game load, and to NPCs through its
    cloak ability.
  - The ability's script, `XPMSEWeaponStyleScaleEffect`, sets the scale of the `WEAPON`, `SHIELD` and sheath nodes through
    RaceMenu's NiOverride (`SetNodeScale`, then `NiOverride.UpdateNodeTransform`).
  - That update rewrites the node's whole local transform from its stored base. For one game update the `WEAPON` node
    holds its skeleton default (local t (0, -2.435, 7.159), rotation (-0.5, -0.5, -0.5, 0.5)) instead of the animated
    value (t (1.510, -3.141, 7.159)). The axe moves about 3.5 units. The next animation update puts it back.
- **Evidence:**
  - A per-frame trace of the player's axe on 2026-12-08 found the bad pose on the engine's own node, after the player's 3D
    update and still at the end of the frame. The hand bone stayed smooth.
  - The reset happened twice per run (about 1 s and 3 s after the load), to the same value both times.
  - A D3D11 burst shows the same tilted frame as native Vulkan.
  - With `XPMSEWeaponStyleScaleEffect.pex` hidden from both XPMSE mods, the node never took the default value in
    1,500 frames, and the burst's worst spike fell from 11-17 to 0.8.
- **Workaround for tests:** ignore one-frame weapon or scabbard jumps in the first few seconds after a load (cs-test config
  `loadflicker`), or hide that script for the run.
- **Status:** a mod issue; nothing for CS to fix.

## Activating plugins whose masters are missing: crash at the first load (not caused by CS)

This one is an engine bug, not related to CS: plain D3D11 shows it the same way. It is listed so the next load-crash hunt
doesn't chase it.

- **Modes:** all, D3D11 included. Seen on AE 1.6.1170.
- **What the player sees:** loading a save from the main menu shows "$SaveGameInactiveContent" (the save uses plugins that
  are present but inactive). Choosing Yes crashes about ten seconds into the load. Choosing No loads normally.
- **Cause:**
  - The save lists plugins that are in the data folder but inactive, and one of their masters is no longer installed
    (seen with the SREX AIO Northern Roads patches after Northern Roads was removed).
  - Yes activates them and asks for a full reset. `Main::ResetGame` frees every form and calls `TESDataHandler::LoadFiles`.
  - LoadFiles checks every active plugin's masters first and returns at the first one that is missing, before loading
    anything. ResetGame ignores that result, so the game carries on with no plugins loaded. CrashLogger shows
    `PLUGINS: Light 0 Regular 0 Total 0`.
  - InitPlayer finds no player base form (form 7), stores null, and `TESObjectREFR::InitItemImpl` reads through it:
    access violation at `SkyrimSE.exe+0x1D74A0` (`mov rax, [rcx+0x30]`, rcx = 0x30), under `Actor::InitItemImpl` on the
    main thread, with the player in no cell.
- **Related:** a Yes whose plugins do load still frees every form while plugins keep pointers they looked up at
  kDataLoaded, which SKSE sends only once. Those pointers then point at freed memory.
- **Workaround:** answer No, or install the missing master, or remove the plugins that need it. Lab runs on such saves
  press the boxes with the `msgbox` step (cs-test config `content-quick`).
- **Status:** an engine and load-order issue; nothing for CS to fix.
