# lcrash: the guest load crash

Lead `lcrash` (phase 1, item F of [continuation-2026-12-01.md](continuation-2026-12-01.md)), branch `fix/load-crash` from
org_integration `39b0ead87`, worktree `org-port-worktrees/lcrash`. /O2 lab builds (`build/Opt`), stage `lcr` (repro and fix
loops) and `lcf` (final), AE 1.6.1170, RTX 5080. Every run had `CS_TEST_BACKGROUND=1`; none needed `CS_TEST_KEEP_DISPLAY_ON`.

## Summary

| | |
|---|---|
| Cause | DXVK's `ComPrivateData` has no lock. The Landscape Seams Fix lane and the main thread tag the same landscape texture at once through the `BSShaderManager::GetTexture` hook (`Vram::Debug::TagGameTexture`), and the entry vector is grown by one thread while the other reads or grows it. It is the race coldstart found (item E), seen at load. |
| Fix | A lock in DXVK's `ComPrivateData` (`extern/dxvk` `3f52f52e`, pin bump `ff54f7a88`). Coldstart's lock in `TagGameTexture` (`0ec2df3fc`) stays: it already covered this caller, and the DXVK lock covers every other private-data writer. |
| Dumps | The crash ends the process by heap fail-fast, which skips every unhandled filter: no dump was ever written. Faults in DXVK or ntdll are now dumped at first chance (`9232ae75e`). |
| The `LandscapeSeamsFix::Reset` fault | A follow-on of the heap corruption, not a separate bug: `loadedQuads` is only touched under `mutex`. |

## Cause and evidence

**The four original runs** (`1201-041448-...-dlss2`, `1201-050353-...-nofg2`, `1201-055343-...-dlss5`, `1201-040008-resize-...-r8`)
were all built before coldstart's `TagGameTexture` lock was merged (`63d7b46d7`, 05:07; fginn's build was `cae25b66d`). Crash
Logger (with PDB support) names `dxvk_d3d11.dll+0x20C717..0x20C723` as `std::_Uninitialized_move<dxvk::ComPrivateDataEntry*>`:
the move of the entry vector into a new buffer while it grows (`push_back` in `ComPrivateData::insertEntry`). The faults read or
write just past a page end (`...F20000`, `...818000`): the move ran past a buffer another thread had already resized.

**The `Reset` fault 4 ms later** is heap corruption. `ComPrivateDataEntry` is 40 bytes, as is a `loadedQuads` node
(`unordered_map<BSGeometry*, QuadKey>`), so both come from the same low-fragmentation heap bucket, and `SetupMaterial` inserts
`loadedQuads` nodes on the main thread in the same window. A stale entry write lands in a reused node, and the render thread's
`Reset` (under its unique lock) follows the corrupt pointer. Other repro runs died in ntdll's heap code (`ntdll+0x2730d`,
`ntdll+0x561f4`) or with no fault logged at all (fail-fast).

**Reproduced with a dump.** With coldstart's lock removed again (build `lcr`, old DXVK), `guest+quick` crashed in the same window
(TruePBR logging the landscape PBR sets) 4 times in 81 boots (`rb15`, `db3`, `da7`, `db8`). `1201-072210-lcr-guest-quick-db8`
has `CommunityShaders.dmp`. The faulting thread:

```
dxvk_d3d11!dxvk::ComPrivateData::findEntry <- ComPrivateData::getData
CommunityShaders!Vram::Debug::TagGameTexture <- TryTag <- BSShaderManager_GetTexture::thunk
SkyrimSE <- LandscapeSeamsFix::CreateResources <- Rebuild <- DrainRebuilds <- org::async lane ("CS task worker 7")
```

The other writer had finished by the dump; the main thread was in the save load, which loads the same landscape textures.

**The mechanism alone, outside the game.** A small program loads a given `dxvk_d3d11.dll`, creates one texture per round and has
8 threads get and set private data on it at once (the tag pattern). With the lab's DXVK (`CS AB nfg`, Nov 25): 5 of 5 runs
failed within about 100 rounds, 3 faults (one at `dxvk_d3d11+0x20c70c`, the same move loop; one in ntdll's heap) and 2 hangs
in a corrupt heap. With the locked DXVK: 5 of 5 runs did 20000 rounds with no fault.

## Changes

- `extern/dxvk` `3f52f52e` on branch `fix/private-data-lock` (from the pin `94f80ed8`): `ComPrivateData` takes a `dxvk::mutex`
  (SRW lock) in `setData`, `setInterface` and `getData`. A replaced or removed entry is destroyed after the lock is released, so
  an interface's `Release` never runs under it. Pin bump in `ff54f7a88`.
- `src/CrashDump.cpp` (`9232ae75e`): a first-chance fault inside `dxvk_d3d11.dll`, `dxvk_dxgi.dll` or `ntdll.dll` writes the
  session's one crash dump at once. Across all of 12-01's runs, first-chance faults in those modules appear only in crashing runs.

## Runs

| Build | Boots | Crashes |
|---|---|---|
| `lcr`: coldstart's lock removed, old DXVK (`ra`, `rb`, `da`, `db`, `t1`) | 81 | 4 (`rb15`, `db3`, `da7`, `db8`) |
| `lcr`: coldstart's lock removed, locked DXVK (`fa`, `fb`) | 40 | 0, and no first-chance fault in any of them |
| `lcf` final (lock kept, locked DXVK): `d3d11+quick`, `guest+quick`, `native-vulkan+quick`, `native-d3d12-quick` (label `q`) | 4 | 0; all pass against their references |

The rate in `guest+quick` (about 5%) is lower than in fginn's runs (3 of 33), so 40 clean boots alone would be weak (13% chance
of none if unfixed); the stress program above is the firmer proof.

## Left

- **DXVK rollout.** The lab mods (`CS AB nfg` and the release AIO) carry DXVK DLLs from Nov 25. Until the locked DXVK is built and
  copied in, only coldstart's `TagGameTexture` lock protects this path. The other private-data writers on game objects
  (`VramLedger` names, Tripwire's graph tag, the texture census sentinel, `Util::SetResourceName`) are protected only by the DXVK
  lock.
- **The guest AI crash at `SkyrimSE+0x2F77A9`** (handler id 20122, Sleeping Giant Inn, AI and FG on) was not hit: these loops never
  reach the inn.

## Proposed decision-log line

lcrash: the guest load crash was DXVK's unlocked COM private data, raced by the Landscape Seams Fix lane and the main thread tagging
one landscape texture (dump in `1201-072210-lcr-guest-quick-db8`); DXVK's `ComPrivateData` takes a lock (dxvk `3f52f52e`), and DXVK
and ntdll faults are dumped at first chance because heap fail-fast skips the unhandled filter.
