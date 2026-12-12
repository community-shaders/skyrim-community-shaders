# cell-free-defer: keep a purged cell's memory until the background loader's task in flight ends

Lead `cellfree`, 2026-12-11, branch `re/cell-free-defer` (feat/render-camera 7944891da6), worktree `org-port-worktrees/wt-a`.
Built by lead `cellfix` (branch `fix/cell-free-defer`) as `src/EngineFixes/CellFreeDeferFix`: section 7 describes what was
built and how it differs from this plan; sections 1-6 are the plan as written, with the temporary-cell and Papyrus findings
added. Ids are Address Library ids (AE 1.6.1170, SE 1.5.97);
addresses are image addresses. Cell offsets are AE first, SE second where they differ (the SE cell is 8 bytes shorter from
`+0x60` on). Background: [lane-task-hang.md](lane-task-hang.md) (the hang, the widening probe, decision 535). RE helpers,
not in git: `org-port-worktrees/_notes/cellfree/dec.py` (decompile by id, callees annotated with ids) and `xr.py` (callers
by id, each tagged with its function's id), both against the Ghidra server.

## Summary

- The grid purge deletes a cell in exactly one place: the worldspace's "drop cell" (AE 20461 / SE 20027), called only by
  `TESDataHandler::UnloadCell` (AE 13721 +0x207 / SE 13623). It unlinks the cell from `cellMap` under the map's spin lock,
  nulls the cell's worldspace pointer, then calls the deleting destructor.
- The background walk (AE 20554 -> 19069 -> 19221) reads the cell's form flags and `cellData` before taking the cell's spin
  lock, then locks it and iterates the cell's **reference table** (not its navmeshes: the stack text's "navmesh infos" is
  the caller's search; the per-cell walk is over references).
- The destructor (AE 18877 / SE 18446) already does the right thing for everything behind the lock: it takes the cell's
  spin lock for the reference release (AE 19410) and the loaded-data free (AE 19192), nulls the table pointer and capacity,
  and leaves the lock released. The hang needs the **block itself** to be freed and reused (the lock word overwritten).
- So the chosen fix runs the destructor **at once, unchanged**, and defers only the free of the cell's 0x148 / 0x140 block
  (plus the 0x28-byte exterior data the walk reads before the lock) until no loader task that began before the drop is
  still running. Every vanilla side effect (unregistration, children deleted, globals cleared) keeps its time and thread;
  only the allocator's reuse of two blocks moves. No form collision is possible.
- The only confirmed reader is the ModelLoader's single `BackgroundProcessThread` (AE 13049 / SE 12902). All its tasks go
  through one indirect call there; wrapping it gives an exact in-flight marker (two atomic stores, no lock, no wait).
  When the loader is idle at the drop, the cell is freed at once, as vanilla.

## 1. Cell teardown

### UnloadCell (AE 13721 / SE 13623), before the drop

Detach (AE 19130), ProcessLists removal, `cellState = 1`, MOPP unload, land data unload, 3D release under the cell lock
(AE 19056), the arrays at `+0xd8`, `+0xf0` (havok water objects), `+0x108`, reference clean-up (AE 19113), middle-low
process flush, AE 19046, AE 18981, grass removal, then, for an exterior cell without form flag bit 13, the drop with the
cell's worldspace (`+0x128` / `+0x120`). Detail: [skyrim-cell-buffer.md](../skyrim-cell-buffer.md#2-unloading-one-cell).

### The drop (AE 20461 / SE 20027)

1. Returns unless `cell->worldSpace == ws`.
2. AE 18225 / SE 17813 on `ws+0x250` (waits for a queued task at the cell's coordinates, demotes its references).
3. Returns, keeping the cell, if its last file is not a master (`TESForm::GetFile(-1)`, `IsESM`): only master-file and
   runtime-created cells are deleted.
4. Unless the id is temporary: BGSSaveLoadGame's "form unloading" (AE 35570 / SE 34648) writes the change buffer.
5. AE 20508 / SE 20065 removes the cell from `ws->cellMap` (scatter table at `ws+0x58`: entries `+0x80`, capacity `+0x64`,
   sentinel `+0x70`) under the global spin lock AE 401117 (`0x143137840`), then sets `cell->worldSpace = null` (AE 19078).
6. `cell->vtbl[0](cell, 1)`: the deleting destructor AE 19303 / SE 18867 (`VTABLE_TESObjectCELL[0]` slot 0), which is the
   destructor (AE 18877 / SE 18446) and then `MemoryManager::Deallocate` (AE 36098; `RE::free` does the same).

**Patch site A:** AE 20461 +0xC1 / SE 20027 +0xBF, 13 bytes, identical on both runtimes:
`48 8B 07  BA 01 00 00 00  48 8B CF  FF 10` (`mov rax,[rdi]; mov edx,1; mov rcx,rdi; call [rax]`), `rdi` = cell.

### The destructor (AE 18877 / SE 18446)

| Step | What (AE) | Cell lock held | What the walk reads there |
|---|---|---|---|
| 1 | vtables reset; release the portal graph | no | |
| 2 | grass extra data: `BGSGrassManager::RemoveCellGrass` | no | |
| 3 | unless `kTemporary` (form flag bit 14): **AE 19410**: takes the cell lock (AE 19189), runs AE 19043 and AE 19458 over the references, releases every `NiPointer<TESObjectREFR>` in the table, frees the entries array, **sets `+0xb0` (entries) and `+0x94` (capacity) to 0**, frees the `+0xc0` array, unlocks; then the land (`+0x70`, deleted through its vtable), the navmesh array (`+0x80`: AE 30351 to the GarbageCollector under the navmesh lock AE 402042, AE 19248, free), the region list extra | **yes** | the reference table and its references |
| 4 | AE 20508 again only if `worldSpace` is set (null after the drop: skipped) | | |
| 5 | AE 19192 / SE 18706: under the cell lock, frees `loadedData` (`+0x130`) | **yes** | lock word |
| 6 | clears AE 400945 / SE 514792 and `TESWaterSystem+0x118` if they point at the cell | no | |
| 7 | `ExtraDataList` clear; **`cellData`** (`+0x68` / `+0x60`): AE 19300 `(data, 1)` at AE 18877 +0x1B6; SE inside ClearData (SE 18447, called at SE 18446 +0x180: SE 18437 then `NiMemFree(data, 0x28)`); then nulls `+0x68` | no | **`cellData+0x18/+0x1c`**, before the lock (AE 19091) |
| 8 | the arrays at `+0x108`, `+0xf0`, `+0xd8`, `+0xc0`; releases `+0xb8`; the reference set's header (AE 19254 on `+0x90`: its entries are already null, so it only zeroes) | no | |
| 9 | `TESFullName`, `TESForm::~TESForm` (AE 14594 / SE 14439): AE 14627 / SE 14471 `(form, force)` removes the id from `allForms` if the entry is this form or missing | no | |
| 10 | the free of the 0x148 / 0x140 block | | **everything**: form flags, lock word, table header |

The spin lock (`+0x120` / `+0x118`: owner thread id, count) has no destructor. After step 5 it reads 0, 0.

### What the background walk touches, and when

AE 20554 / SE 20106 (the worldspace's "for each reference in range", a spiral over cells) and AE 19069 / SE 18600:

1. the `cellMap` buckets, no lock (inlined copies of AE 13641 / SE 13549);
2. `cell+0x10` (form flags bit 3), `cell+0x40` (interior flag), `cellData` through AE 19091 / SE 18622;
3. locks the cell's spin lock (a write), then AE 19221 iterates the reference table (`+0x88`: capacity `+0x94`, entries
   `+0xb0`), taking and dropping a reference on each `TESObjectREFR`, reading its position, calling the search's callback;
4. unlocks.

Against the destructor run at once with the block kept:

- walker inside its lock: steps 3 and 5 wait for it (the destructor's own lock, vanilla behaviour), so it iterates an intact
  table;
- walker between the bucket read and the lock: it reads flags from the kept block, then locks a released lock word, finds
  entries null and capacity 0, and returns. Correct;
- walker in 2 while step 7 runs: it may load the `cellData` pointer before the null and read it after the free. That is the
  one read the block alone does not cover, so the fix also keeps the exterior data (section 3).

Lanehang's note that "the destructor frees the cell's navmesh array, which the loader would then walk" does not hold: the
walk never reads `+0x80`.

## 2. The loader side

### The thread and its task loop

- `ModelLoader` (global AE 400332) creates exactly one `BackgroundProcessThread` (AE 13051, stored at `ModelLoader+0xB0`,
  named "BackgroundProcessThread"; vtable AE 187134 / SE 230127, slot 1 is the thread function). The vtable's only other
  users are its constructor and destructor (AE 13047 / 13048).
- Thread function AE 13049 / SE 12902, per task: `WaitForSingleObject(thread+0x58)` (its semaphore), CAS the task's state
  (`task+0xC`) to **3**, call **`task->vtbl[5]`** (`+0x28`, the run), on success post the task to the IOManager's finished
  queue (`[AE 411121]+0xE0`, finished on the main thread), CAS 3 to **5**, `ReleaseSemaphore`. `thread+0x68` counts
  batches, not tasks: no usable epoch.
- Task states (from AE 75637, the main thread's wait): 0/1 queued (the waiter claims with 6 and runs it on the main thread;
  1 is first pulled from the queue, AE 75634), 3 running on the loader, 5 run by the loader, 2-4 in progress elsewhere (help,
  pause, retry), 6 claimed. The finish is vtable slot 3 (`+0x18`, AE 75761).
- The engine's guard: the IOManager pause callbacks (`IOManager+0x118/+0x120` = AE 13120 / 13121, through AE 75712 / 75713)
  take and hold the thread's semaphore, so no task runs. `TES::UpdateGridCells` (AE 13288 / SE 13148) uses them only around
  a whole-grid reload; `TESWorldSpace::LoadCell` (AE 20460 / SE 20026) uses them when called off the IO thread. The
  incremental shift and purge run unpaused.

**Patch site B (the run):** AE 13049 +0x1AA / SE 12902 +0xFA, 9 bytes, identical on both runtimes:
`48 8B 07  48 8B CF  FF 50 28` (`mov rax,[rdi]; mov rcx,rdi; call [rax+0x28]`), `rdi` = task. After it the code tests `al`
and uses only callee-saved registers.

Tasks a waiter runs inline on the main thread (states 0/1) do not pass this site; they cannot overlap a main-thread drop.
A run that waits on another task and runs it inline on the loader thread stays inside the outer run: conservative.

### Readers of `cellMap` without the map's lock

The unlocked lookup AE 13641 / SE 13549 has about 55 call sites, AE 20554 and AE 19069 more (AI package, combat and detection
code through AE 13700, `TESDataHandler::CreateReferenceAtLocation` AE 13723, `TESObjectREFR::MoveRefToNewSpace` AE 19799,
save/load AE 35706 / 35707 / 35717, the TES grid functions, `LoadCell`, `GetCellByPosition` AE 20504, the console's
`CenterOnExterior` / `CenterOnWorld`, `Actor::SetParentCell` AE 37304, `papyrus::Actor::UnLockOwnedDoorsInCell` AE 54776).

- **Confirmed background:** the ModelLoader thread, `Actor::Load3D` (AE 37177 ... 37986, 39112, 39111, 29254, 29262, 28500,
  28501) into AE 20554, in the hang's stack. Any other lookup reached from a run on that thread is covered too: the marker
  brackets the whole run, not one read site.
- **Main thread or frame-synchronised (by call graph, not captured):** AI runs on the main thread or in AI job phases the
  main thread joins before the grid update; the grid functions, console, save/load and `LoadCell` from the grid run on the
  main thread. `CellLoaderTask` (AE 18529 / 18530) is queued on `IOManager+0xE0`, the queue the loader posts finished tasks
  to, so by inference it runs where finished tasks do (the main thread); it is also a deleter (AE 18530 calls UnloadCell).
- **Papyrus and other threads (cellfix):** the only Papyrus native among the callers of AE 13641, 20504, 20554 and 19069 is
  `Actor.UnlockOwnedDoorsInCell` (AE 54776, bound in AE 54784 +0x5225). It walks its actor's `parentCell` (AE 19069) only when
  that cell is an interior, and the grid purge drops only exterior cells; its name string has one reference (the bind), so it
  is not marked callable from tasklets and runs frame-synchronised on the main thread. Other natives reach cells through
  engine calls (`PlaceAtMe` into `CreateReferenceAtLocation` AE 13723, `MoveTo` into `MoveRefToNewSpace` AE 19799), which
  are likewise not tasklet-callable. Off the loader, many threads do call these functions (in lockstep the game's update
  and its jobs run on CS's simulation lane and host workers), but the run-time census (section 7) found none of them inside
  one while a drop ran: they are synchronised with the grid update.
- **Not verified:** any CS or DCLF job that runs beside the grid update, beyond what the census saw.

## 3. What to defer

| Option | Verdict |
|---|---|
| **Run the destructor at once; defer the free of the block and of the exterior data** | **Chosen.** The destructor's locked steps already make every read behind the lock safe; keeping the block keeps the lock word and the table header; keeping the exterior data covers the one read before the lock. |
| Defer the whole delete (destructor and free) | Works for the walk, but leaves the cell's children (land, navmeshes, references: forms with their own ids) registered until the late destructor, so a `LoadCell` of the same coordinates in the window could reuse one by id and the late destructor would then delete or release it under the new cell. Needs the cell unregistered and the globals cleared early by hand. Keep only as a fallback if the census finds a reader that makes virtual calls on cells (a destructed cell's vtable is `BaseFormComponent`'s). |
| Defer only the memory the walk reaches, by splitting the destructor | Not needed: the destructor's own order already does it, except for the exterior data, which a call-site hook covers. |
| Validate the cell in the walk (the probe's vtable check) | No: not a lifetime guarantee, and the block can be reused with a cell vtable again. |
| Pause the loader around the purge (AE 75712 / 75713) | Correct, but a main-thread wait for the task in flight; rejected by the user. |

Nothing about forms changes: the cell leaves `allForms` in its destructor at the vanilla time, the children are deleted at the
vanilla time, `LoadCell` (AE 20460) allocates a fresh cell on a `cellMap` miss (it never looks the id up to reuse a form), and
the kept block is just memory the allocator cannot hand out yet.

## 4. The epoch

State, all in the fix's translation unit:

- `std::atomic<uint64_t> g_epoch` (starts at 1).
- `std::array<std::atomic<uint64_t>, 8> g_slots`: `kIdle` (`UINT64_MAX`) or the epoch its thread's current run began in. A
  thread claims a slot on its first run (`thread_local` index). Only the loader thread uses one; the spare slots are for
  readers the census may find.
- A FIFO of `{block, exteriorData, stamp, time}`, touched only by the main thread.

Run site (loader thread):

```
slot.store(g_epoch.load())        // seq_cst (xchg): visible before the run reads cellMap
r = task->vtbl[5](task)
slot.store(kIdle)                 // release
return r
```

Drop site (the thunk at patch site A):

```
if (not main thread) { cell->vtbl[0](cell, 1); count off_main; return; }   // vanilla
drain()
stamp = g_epoch.fetch_add(1)      // after the unlink: site A follows AE 20508
if (every slot > stamp) { cell->vtbl[0](cell, 1); return; }                // loader idle: vanilla
t_dropping = {cell, nullptr}      // thread-local, read by the exterior-data hook
cell->vtbl[0](cell, 0)            // the destructor, unchanged, without the free
push {cell, t_dropping.data, stamp}
t_dropping = {}
```

Exterior-data hook (patch site C, inside the destructor): AE 18877 +0x1B6 is `call AE 19300` with `rcx` = data, `edx` = 1;
SE 18446 +0x180 is `call SE 18447` (ClearData) with `rcx` = cell. When the call belongs to the cell being dropped (AE:
`data == t_dropping.cell->cellData`; SE: `rcx == t_dropping.cell`), AE keeps `data` instead
of calling 19300; SE moves `cell+0x60` into `t_dropping.data`, nulls it, and calls 18447 (which then frees nothing, and clears
the rest as usual). Otherwise both call through unchanged. The deferred release later is `AE 19300(data, 1)` or
`SE 18437(data)` then `RE::free(data)`.

`drain()` (main thread): pop from the front while every slot is greater than the front's stamp; release its exterior data,
then `RE::free(block)`. Stamps increase along the FIFO, so it stops at the first entry still covered.

Why no lock is needed: a run that began before the unlink published an epoch at or below the stamp before reading
`cellMap`, so it holds the block until it ends. A run that loaded an older epoch but published it after the drop's check
started its `cellMap` reads after that check, hence after the unlink (x86: the drop's locked `fetch_add` drains the unlink's
stores before the check loads the slot; the reader's `xchg` orders its later loads), so it cannot find the cell. A run that
loaded a newer epoch cannot find it either.

Who frees, when, and the bound:

- The main thread, at each call of patch site A (one or two per grid shift). A kept entry is 0x148 + 0x28 bytes plus the
  exterior data's two small sub-blocks, so a few held for a while cost nothing; no other drain point is needed. Log once past
  1024 pending entries (only a loader stuck in one task could get there), and never free early.
- Save load, new game, worldspace change, `coc` / fast travel: the whole-grid paths pause the loader (AE 75712) or run while it
  is idle, so their drops free at once and drain anything pending. Nothing holds a pointer into a kept block except a loader
  run in flight, so a revert cannot reach one.
- Shutdown: pending blocks are leaked at process exit.

## 5. The fix (as planned; see section 7 for what was built)

Files: `src/EngineFixes/CellFreeDeferFix.h` and `src/EngineFixes/CellFreeDeferFix.cpp`; register
`static CellFreeDeferFix cellFreeDeferFix;` in `EngineFix::GetOnPostPostLoadFixesList()` (`src/EngineFix.cpp`).
Self-contained: CommonLib, `REL`, the SKSE trampoline, `stl::write_thunk_call` and `::Testing::RegisterExitReport` (as
`BipedRootLifetimeFix` uses it); no DCLF, lane, ORG or render-graph code.

`Install()` (post-post-load, on the main thread; record `GetCurrentThreadId()` as the main thread):

1. Verify the bytes at all three sites; if any differs (another mod, an unverified runtime) log a warning and install
   nothing, as `LightListSearchFix` does.
   - A: `REL::RelocationID(20027, 20461)` + `REL::Relocate(0xBF, 0xC1)`: `48 8B 07 BA 01 00 00 00 48 8B CF FF 10`.
   - B: `REL::RelocationID(12902, 13049)` + `REL::Relocate(0xFA, 0x1AA)`: `48 8B 07 48 8B CF FF 50 28`.
   - C: `REL::RelocationID(18446, 18877)` + `REL::Relocate(0x180, 0x1B6)`: an `E8` to SE 18447 / AE 19300.
2. B first (the marker must exist before anything is deferred): write `48 8B CF` (`mov rcx,rdi`), a 5-byte trampoline call
   to `RunTask(task)` at +3, `90`.
3. C: `stl::write_thunk_call` (it only acts while `t_dropping` names the cell).
4. A: write `48 8B CF`, a 5-byte trampoline call to `DropCell(cell)` at +3, five `90`.
5. Engine calls by id: AE 19300 (`REL::ID(19300)`, AE only), SE 18437 (`REL::ID(18437)`, SE only), SE 18447 through the
   thunk's saved `func`.

Exit report `cell_free_defer`: `drops`, `immediate`, `deferred`, `freed_late`, `pending_max`, `max_wait_ms`, `off_main`,
`temporary` (deferred cells with `kTemporary`, see Risks).

Must not change: anything vanilla does before site A; the destructor's code and order (it runs unmodified except that one
release is postponed); the deleter's thread; any other delete path (AE 13694's form removal, TESDataHandler teardown);
behaviour when the loader is idle (immediate delete; the extra cost is one `fetch_add` and a load per slot).

## 6. Test

Base: lanehang's widening probe (`_notes/lanehang/cell-race-probe.patch`, `cellrace150.toml`: `vram-defrag`'s flight at
9000 units a second, native D3D12, lockstep and decoupled). Two probe changes: its `CellDelete` hook records every cell
passed to AE 20461 that left the map (`+0x128` null afterwards), whatever its vtable; its walk check reads the walked cell's
first qword and classifies it: the cell vtable (alive), `RE::VTABLE_BaseFormComponent[0]` and in the recorded list (destructed
and kept by the fix: an **absorbed hit**), anything else (stale: freed and reused).

| Run | Expect |
|---|---|
| fix off, 150 ms, lockstep and decoupled | as in lane-task-hang.md: about one stale cell per flight (a freed block, or the `BSLightingShaderProperty` signature) |
| fix on, 150 ms, lockstep and decoupled, three flights each | **0 stale**, absorbed hits > 0 over the set (the race happened and was absorbed), `deferred` > 0, `freed_late` = `deferred` minus pending at exit, `pending_max` in single digits, `off_main` 0, no hang, no new warnings |
| fix on, no probe: plain flight, then a `coc` and a save-load cycle | nothing pending after the load, frame time unchanged |

Thread census (a separate probe, not the fix): log thread ids that enter AE 13641, AE 20504 and AE 20554 other than the main
and loader threads, over the flight and a Papyrus-heavy save. Anything found needs its own slot (a `RunTask`-style bracket at
its task boundary) before the fix can claim to cover it.

## 7. What was built (cellfix)

`src/EngineFixes/CellFreeDeferFix.h/.cpp`, registered first after `BipedRootLifetimeFix` in
`EngineFix::GetOnPostPostLoadFixesList()`; `tools/re/address_audit.py` lists its one bare id (SE 18437). As planned (sections
4 and 5), with these differences:

- **Any dropping thread.** The plan restricted deferral to the main thread. In lockstep the grid purge runs on CS's simulation
  lane (seven different threads over one census run), in decoupled on the main thread. The epoch argument does not depend on
  the dropping thread, so `DropCell` defers on any thread; the pending list is a lock-free stack (crashsweep) that only
  dropping threads and the exit report touch; the loader shares only the slots. A drop pushes its entry with one
  compare-exchange; `Drain` takes the whole stack with one exchange, frees every entry no slot covers, and pushes the rest
  back. Nothing pops a single entry, so there is no ABA, and an entry is in one thread's hands from the exchange until it is
  freed or pushed back. The stamp and the slots, not the list, decide when a block may be freed; the ordering argument is in
  the comment on `Drain`. `off_main` counts drops off the thread that ran `Install` and is
  informational.
- **Only the exterior data's block is kept.** The walk reads only `cellData+0x18/+0x1c` (AE 19091), so the hook frees the
  data's two sub-blocks at the vanilla time and keeps the 0x28-byte block: AE calls `19300(data, 0)` in place of
  `19300(data, 1)`; SE takes `cell+0x60` out before ClearData (SE 18447) and calls SE 18437 on it right after, the order
  ClearData would have used. The deferred free is `RE::free` on the cell block and the data block (the same deallocator as
  AE 36098 / `NiMemFree`).
- **`temporary` counts every drop of a `kTemporary` cell**, deferred or not; such cells are not handled (Risks).
- **Exit report** `cell_free_defer`: `drops`, `immediate`, `deferred`, `freed_late`, `pending_at_exit`,
  `deferred_bytes_at_exit`, then a drain at exit and `pending_after_drain`, `deferred_bytes_after_drain` (a leak would stay
  here), `pending_max`, `peak_deferred_bytes`, `max_wait_ms`, `off_main`, `temporary`, `slot_overflow`.
- Drains happen only at drops, so a kept block can wait until the next grid shift (`max_wait_ms` up to 24 s in the probe runs,
  9 s without the probe); it is at most a few hundred bytes per cell.

### Results (AE 1.6.1170, 1080p, build `fix/cell-free-defer`)

Probe: `_notes/cellfix/cell-race-census-probe.patch` (lanehang's probe with the section 6 classification, plus the census),
configs `cellrace150.toml`, `cellplain.toml` (flight, save, load, `coc Riverwood`), `cellcensus.toml` in `_notes/cellfix/`.
Fix-off baseline: lanehang's `1211-124251-...-race150-decoupled` and `1211-124359-...-race150-lockstep` (one stale cell each).

| Run (`C:\Modding\CS-AB\runs\1211-...-cellfix-...`) | Walks | Stale | Absorbed | Drops | Deferred | `pending_max` / peak bytes | After drain |
|---|---|---|---|---|---|---|---|
| `133952` race150 decoupled-1 | 176 | 0 | 1 | 103 | 71 | 17 / 6256 | 0 |
| `134439` race150 decoupled-2 | 213 | 0 | 0 | 103 | 82 | 17 / 6256 | 0 |
| `134551` race150 decoupled-3 | 238 | 0 | 2 | 103 | 80 | 17 / 6256 | 0 |
| `134354` race150 lockstep-2 | 226 | 0 | 1 | 103 | 69 | 17 / 6256 | 0 |
| `134506` race150 lockstep-3 | 236 | 0 | 1 | 103 | 70 | 17 / 6256 | 0 |
| `135103` race150 lockstep-5 | 213 | 0 | 1 | 103 | 67 | 17 / 6256 | 0 |
| `134719` race150 native Vulkan | 191 | 0 | 1 | 103 | 69 | 17 / 6256 | 0 |
| `134825` race150 guest | 190 | 0 | 1 | 103 | 70 | 17 / 6256 | 0 |
| `134759` plain lockstep (no probe) | | | | 127 | 16 | 3 / 1104 | 0 (0 pending at exit) |
| `134932` plain decoupled (no probe) | | | | 127 | 23 | 3 / 1104 | 0 (0 pending at exit) |

Every absorbed hit logged the kept cell with lock words 0 0 and capacity 0: the walker found a released lock and an empty
table, as section 1 predicts. `temporary` and `slot_overflow` were 0 in every run; `freed_late` equalled `deferred` after the
exit drain. `1211-134623-...-lockstep-4` crashed 625 frames after world-ready in the GarbageCollector's biped destructor
(AE 15656 -> 15208, `BipedRootLifetimeFix` on the stack), not in cell code; it is
`BipedRootLifetimeFix`'s pin on the wrong node (`oneoff-crashes.md`, section 3).

Lock-free list (crashsweep, RX 7800 XT, native D3D12, the same probe and flight):

| Run (`...\runs\1211-...-crashsweep-fix-...`) | Walks | Stale | Absorbed | Drops | Deferred = freed late | `pending_max` | At exit / after drain |
|---|---|---|---|---|---|---|---|
| `182234` race150 lockstep-1 | 186 | 0 | 1 | 103 | 76 | 17 | 1 / 0 |
| `182940` race150 lockstep-2 | 171 | 0 | 1 | 103 | 78 | 17 | 1 / 0 |
| `182827` race150 decoupled-1 | 205 | 0 | 1 | 103 | 70 | 17 | 1 / 0 |
| `183049` race150 decoupled-2 | 225 | 0 | 0 | 103 | 74 | 19 | 1 / 0 |

Without the probe (`1211-184101-crashsweep-final-native-d3d12-cellplain-cs-final-plain-lock`, lockstep): 127 drops, 16 deferred,
0 pending at exit.

The hang's original configuration, unwidened (crashsweep, native D3D12, decoupled, the 12 s of the flight around the point where
it hung): three runs passed. The hang was on an RTX 5080 and these ran on an RX 7800 XT; the race is between engine threads, but
the GPU changes their timing. It was seen once in the original configuration, so three clean runs prove little by themselves.
The counters say more: 79 of 180 drops came while a loader task ran, so each of those cells was freed under a task that could
still have held it before the fix. All 79 were freed after the task; `temporary` and `slot_overflow` stayed 0.

| Run (`...\runs\1211-...-crashsweep-native-d3d12-gridhang-...`) | Drops | Deferred = freed late | `pending_max` | At exit / after drain |
|---|---|---|---|---|
| `182100` cs-grid-1 | 60 | 28 | 4 | 1 / 0 |
| `182624` cs-grid-2 | 60 | 10 | 2 | 1 / 0 |
| `182721` cs-grid-3 | 60 | 41 | 5 | 1 / 0 |

Census (`135254` lockstep, `135424` decoupled): 146k and 145k calls of AE 13641 / 20504 / 20554 / 19069 from 16 threads; at
each of 334 drops per run, no thread other than the dropping thread and the loader was inside one of them.

## Risks

- **`kTemporary` cells (answered by cellfix).** Step 3 (the locked reference release) is skipped for a cell with form flag
  bit 14; its reference table is then torn down at step 8 (AE 19254 on `+0x90`) without the cell lock, beside a walker
  inside the lock: a vanilla race the kept block does not cover. It cannot happen in the game as shipped:
  - No engine code marks a cell temporary. The generic setter `TESForm::SetTemporary` (AE 14642: unregisters the form and
    sets bit 14) has 30 callers, all on references, actors, NPCs, image space modifiers or console scratch forms; the only
    inline `or [reg+0x10], 0x4000` stores (AE 14642 +0x24, AE 24236 +0x1ca) and every `bts reg, 14` in the image are outside
    the cell code.
  - The cell constructor (AE 18876) sets only bit 3. Every creator (AE 20460 `LoadCell`, 13710 the runtime exterior cell
    for coordinates no file defines, 13711 the runtime interior, 20526 / 20529 / 20541 the worldspace's persistent cell,
    20543 the sky cell, 18861 the form factory) leaves bit 14 clear.
  - The one way in is the file: the form header load (AE 13996) sets `formFlags = record flags | (old & 0x604000)`, so a
    cell whose first defining record carries record flag 0x4000 (Partial Form; `LoadCell` skips the full load of a later
    record with it) would get bit 14. No CELL record in Skyrim.esm, Update.esm, the three DLC or the twelve Creation Club
    masters installed here has it (scanned: 77,684 CELL records, 77,162 exterior; `_notes/cellfix/esmscan.py`). A mod's
    master whose new exterior cell is flagged partial is the only route.
  - Runtime-created exterior cells (AE 13710, from `CellLoaderTask` AE 18527 and the grid functions when no file has the
    coordinates) do reach the drop's delete (no file, so not kept as a non-master cell; their id is temporary, so the drop
    skips only the change-form write), but they are not `kTemporary`: they take the normal locked path, and the fix covers
    them like any other cell.
  The fix counts `temporary` at every drop and does not handle them; a non-zero count would point at such a mod.
- **Readers the census cannot see.** The epoch covers the loader thread only. The census saw no other reader overlap a drop,
  but it only sees threads inside AE 13641 / 20504 / 20554 / 19069 (not the inlined copies of the lookup, nor a caller that
  keeps a cell pointer after the lookup returns), over two flights. A reader that calls virtual functions on a cell it found
  would need the whole-delete fallback.
- **The `cellMap` storage itself (out of scope).** The walk reads the bucket array without a lock; a `LoadCell` that grows the
  table frees the old array under it. Separate race, not seen, untouched by this fix.
- **Deleters on other threads.** Handled like the main thread (section 7). A drop inside a loader run (`CellLoaderTask` run by
  the loader, if it ever is) finds its own slot at or below the stamp and keeps the cell until that run ends: still correct.
- Three mid-function patches; another plugin patching any of them disables the fix (checked at install). Verified on AE
  1.6.1170 and SE 1.5.97; other AE builds resolve through the ids and rely on the byte check.
