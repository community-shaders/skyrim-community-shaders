# patch-cache: the cost of judging calls through other plugins' handle patches (2026-12-11)

Lead `patchcache`, branch `fix/patch-cache` from `9a8dbebf85` (decision 527). Follows decision 522
([mod-repro.md](mod-repro.md)).

## Cost before

`Tripwire::Detail::ThroughPatches` runs for every handle method call. Calls from the game or CS leave after two address
range checks. For any other caller (another plugin, or a patch in a handle slot) it looked up the caller's function in the
unwind tables, walked every slot of the device and context vtables (about 150) reading the head of CS's method in each, did
two unwind lookups for each patched slot, and captured 32 stack frames when the caller was inside a patch.

Measured with an uncommitted probe (rdtsc around the work past the early exit, totals per 600 presents), `native-vulkan+mod-repro`,
lab CPU shared with other leads' builds:

| run | foreign calls / frame | through a patch | mean per call | ms / frame (CPU, all threads) |
| --- | --- | --- | --- | --- |
| no mods | 0 | 0 | - | 0 |
| HitchHunter | 1.4-17 (creates while streaming) | ~100% | 3.0-4.6 us | 0.005-0.058 |
| HitchHunter + CinematicDoF | 56-102 (CinematicDoF's binds and dispatches) | 2-34% | 1.6-1.9 us | 0.10-0.17 |

Nearly every foreign call under HitchHunter is the game's or CS's create returning into HitchHunter's patch of slot 3 or 5.
The first call of a run costs up to 12 ms (first log line and module lookups), before and after.

## Fix

- A `PatchMap` holds where the patches lead for one state of both vtables and the first 16 bytes of CS's method in each slot.
  It is published through an atomic pointer and checked against the live slots on each foreign call (pointer compares and the
  code heads); a mismatch builds a new one. A state seen before reuses its map, so a plugin that patches and restores a slot
  repeatedly does not grow the list. The list's mutex is taken only when a slot changed; readers take no lock and maps are
  never freed. A patch made after the first registration, or removed, changes the state; each new state is logged once.
- Each thread keeps 64 call-site verdicts keyed by return address and map: a repeat call site costs a lookup, not an unwind
  lookup and a slot walk.
- The stack walk for a call through a patch captures only as many frames as reached the patch's caller last time, and the
  full 32 when the caller is not there.

## Cost after

| run | mean per call | ms / frame |
| --- | --- | --- |
| HitchHunter | 1.6-3.0 us (the stack walk) | 0.003-0.039 |
| HitchHunter + CinematicDoF | 0.45-0.51 us | 0.03-0.045 |

The no-mods path is unchanged (range checks only). What remains for a foreign call is the slot check (about 250 pointer
compares and code-head reads); for a call through a patch, the stack walk, which the verdict cannot replace since the patch's
caller differs per call.

## Evidence

Runs (stage `patchcache`): `pc-before-hitch`, `pc-before-hitchcdof`, `pc-before-nomods` (probe, base code);
`pc-after-hitch`, `pc-after-hitchcdof` (probe, fix); `pc-hitch5`, `pc-nomods` (fix, no probe). All passed with no failed
view; both HitchHunter slots are found and logged as before.

## Left

- Native D3D12 was not run: `ThroughPatches` does not depend on the backend.
- A plugin DLL unloaded and another loaded at the same address could keep a stale verdict until the slots change. SKSE
  plugins are not unloaded.
