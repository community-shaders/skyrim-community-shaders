#include "CellFreeDeferFix.h"

#include "Testing/Testing.h"

#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

namespace
{
	using Clock = std::chrono::steady_clock;

	// A slot holds the epoch its thread's current loader task began in, or kIdle.
	constexpr std::uint64_t kIdle = UINT64_MAX;
	constexpr std::size_t kSlots = 8;
	constexpr std::size_t kPendingWarning = 1024;
	constexpr std::uint32_t kTemporaryFlag = 1u << 14;  // TESForm::RecordFlags::kTemporary

	// Cell layout, SE first (the SE cell is 8 bytes shorter from +0x60 on).
	constexpr std::size_t kExteriorDataSize = 0x28;
	std::size_t g_cellSize = 0;                        // 0x140 / 0x148
	std::ptrdiff_t g_cellDataOffset = 0;               // TESObjectCELL::cellData: 0x60 / 0x68
	constexpr std::ptrdiff_t kCellFlagsOffset = 0x40;  // cellFlags; bit 0 is kInterior

	std::atomic<std::uint64_t> g_epoch{ 1 };
	std::array<std::atomic<std::uint64_t>, kSlots> g_slots{};
	std::atomic<std::uint32_t> g_slotsClaimed{ 0 };
	thread_local int t_slot = -1;

	/** @brief The cell whose destructor DropCell is running without the free, and the exterior data block kept from it. */
	thread_local std::uintptr_t t_droppingCell = 0;
	thread_local void* t_keptData = nullptr;

	struct Pending
	{
		void* cell;
		void* data;
		std::uint64_t stamp;
		Clock::time_point time;
	};

	// Touched by the dropping threads (the grid purge runs on the main thread, or on CS's simulation lane when it runs the
	// game's update) and once by the exit report; never by the loader, which shares only the slots with them.
	std::mutex g_pendingLock;
	std::vector<Pending> g_pending;
	std::size_t g_pendingBytes = 0;

	std::atomic<std::uint64_t> g_drops{ 0 };
	std::atomic<std::uint64_t> g_immediate{ 0 };
	std::atomic<std::uint64_t> g_deferred{ 0 };
	std::atomic<std::uint64_t> g_freedLate{ 0 };
	std::atomic<std::uint64_t> g_offMain{ 0 };  // drops on a thread other than the game's main thread (the simulation lane's)
	DWORD g_mainThread = 0;                     // the thread that ran Install (post-post-load): the game's main thread
	std::atomic<std::uint64_t> g_temporary{ 0 };
	std::atomic<std::uint64_t> g_slotOverflow{ 0 };
	std::size_t g_pendingMax = 0;
	std::size_t g_pendingBytesMax = 0;
	std::int64_t g_maxWaitMs = 0;
	bool g_warnedPending = false;

	/** @brief True while a loader task that began at or before a_stamp may still be running. */
	bool Covered(std::uint64_t a_stamp)
	{
		for (const auto& slot : g_slots)
			if (slot.load(std::memory_order_seq_cst) <= a_stamp)
				return true;
		return false;
	}

	std::size_t EntryBytes(const Pending& a_entry)
	{
		return g_cellSize + (a_entry.data ? kExteriorDataSize : 0);
	}

	/** @brief Frees the kept blocks no running loader task can still hold. The list is short (single digits). */
	void DrainLocked()
	{
		for (auto it = g_pending.begin(); it != g_pending.end();) {
			if (Covered(it->stamp)) {
				++it;
				continue;
			}
			const auto entry = *it;
			it = g_pending.erase(it);
			g_pendingBytes -= EntryBytes(entry);
			if (entry.data)
				RE::free(entry.data);
			RE::free(entry.cell);
			g_freedLate.fetch_add(1, std::memory_order_relaxed);
			const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - entry.time).count();
			g_maxWaitMs = (std::max)(g_maxWaitMs, static_cast<std::int64_t>(waited));
		}
	}

	using DeletingDtor = void (*)(void*, std::uint32_t);

	DeletingDtor GetDeletingDtor(void* a_cell)
	{
		return (*reinterpret_cast<DeletingDtor**>(a_cell))[0];
	}

	/**
	 * @brief Patch site B, the loader thread's task run (`task->vtbl[5](task)` in BackgroundProcessThread's loop). Publishes
	 * the epoch the run began in before the run can read cellMap, and clears it after.
	 */
	bool RunTask(void* a_task)
	{
		using Run = bool (*)(void*);
		const auto run = (*reinterpret_cast<Run**>(a_task))[5];
		if (t_slot < 0) {
			const auto claimed = g_slotsClaimed.fetch_add(1, std::memory_order_relaxed);
			if (claimed >= kSlots) {
				// Only one BackgroundProcessThread exists; a run here keeps the vanilla race, counted.
				g_slotOverflow.fetch_add(1, std::memory_order_relaxed);
				return run(a_task);
			}
			t_slot = static_cast<int>(claimed);
		}
		auto& slot = g_slots[t_slot];
		const bool outer = slot.load(std::memory_order_relaxed) == kIdle;
		if (outer)
			slot.exchange(g_epoch.load(std::memory_order_seq_cst), std::memory_order_seq_cst);  // xchg: before the run's loads
		const bool result = run(a_task);
		if (outer)
			slot.store(kIdle, std::memory_order_release);
		return result;
	}

	/**
	 * @brief Patch site A, the drop's `cell->vtbl[0](cell, 1)`, after the cell left cellMap. Deletes at once when no loader
	 * task that began before now is running; otherwise runs the destructor without the free and keeps the block.
	 */
	void DropCell(void* a_cell)
	{
		g_drops.fetch_add(1, std::memory_order_relaxed);
		const auto deletingDtor = GetDeletingDtor(a_cell);
		// A kTemporary cell's destructor skips the locked reference release (it empties the table later without the cell's
		// lock), so the kept block alone would not cover a walker inside the lock. No engine code marks a cell temporary;
		// only a defining record with flag 0x4000 could (see the plan). Counted, not handled.
		if (*reinterpret_cast<const std::uint32_t*>(reinterpret_cast<std::uintptr_t>(a_cell) + 0x10) & kTemporaryFlag)
			g_temporary.fetch_add(1, std::memory_order_relaxed);
		if (GetCurrentThreadId() != g_mainThread)
			g_offMain.fetch_add(1, std::memory_order_relaxed);
		{
			std::scoped_lock lock(g_pendingLock);
			DrainLocked();
		}
		// After the unlink (the drop removed the cell from cellMap under the map's lock just before): a run that loads a
		// later epoch reads cellMap after this and cannot find the cell.
		const auto stamp = g_epoch.fetch_add(1, std::memory_order_seq_cst);
		if (!Covered(stamp)) {
			g_immediate.fetch_add(1, std::memory_order_relaxed);
			deletingDtor(a_cell, 1);
			return;
		}
		t_droppingCell = reinterpret_cast<std::uintptr_t>(a_cell);
		t_keptData = nullptr;
		deletingDtor(a_cell, 0);  // the destructor, unchanged; the exterior data hook keeps that block
		const Pending entry{ a_cell, t_keptData, stamp, Clock::now() };
		t_droppingCell = 0;
		t_keptData = nullptr;
		g_deferred.fetch_add(1, std::memory_order_relaxed);
		std::scoped_lock lock(g_pendingLock);
		g_pending.push_back(entry);
		g_pendingBytes += EntryBytes(entry);
		g_pendingMax = (std::max)(g_pendingMax, g_pending.size());
		g_pendingBytesMax = (std::max)(g_pendingBytesMax, g_pendingBytes);
		if (g_pending.size() > kPendingWarning && !g_warnedPending) {
			g_warnedPending = true;
			logger::warn("[Engine Fixes] Cell Free Defer: {} purged cells wait for a background loader task that began before them", g_pending.size());
		}
	}

	/** @brief Patch site C (AE): the destructor's `AE 19300(cellData, 1)`. For the cell being dropped, frees the exterior data's contents now and keeps its block. */
	struct ReleaseExteriorDataAE
	{
		static void* thunk(void* a_data, std::uint32_t a_flags)
		{
			if (t_droppingCell && a_data == *reinterpret_cast<void**>(t_droppingCell + g_cellDataOffset)) {
				t_keptData = a_data;
				return func(a_data, 0);
			}
			return func(a_data, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief Patch site C (SE): the destructor's `SE 18447(cell)` (ClearData), which frees the exterior data with its contents.
	 * For the cell being dropped, takes the data out first, then frees its contents (SE 18437) where ClearData would have.
	 */
	struct ClearDataSE
	{
		static void thunk(std::uintptr_t a_cell)
		{
			void* kept = nullptr;
			if (t_droppingCell && a_cell == t_droppingCell && !(*reinterpret_cast<const std::uint16_t*>(a_cell + kCellFlagsOffset) & 1)) {
				auto& data = *reinterpret_cast<void**>(a_cell + g_cellDataOffset);
				kept = data;
				data = nullptr;
			}
			func(a_cell);
			if (kept) {
				REL::Relocation<void (*)(void*)> releaseContents{ REL::ID(18437) };
				releaseContents(kept);
				t_keptData = kept;
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	bool VerifyCall(std::uintptr_t a_address, std::uintptr_t a_target)
	{
		if (*reinterpret_cast<const std::uint8_t*>(a_address) != 0xE8)
			return false;
		const auto rel = *reinterpret_cast<const std::int32_t*>(a_address + 1);
		return a_address + 5 + rel == a_target;
	}
}

void CellFreeDeferFix::Install()
{
	if (REL::Module::IsVR()) {
		logger::info("[Engine Fixes] {} not applied: no verified VR addresses", GetName());
		return;
	}
	const bool ae = REL::Module::IsAE();
	g_cellSize = ae ? 0x148 : 0x140;
	g_cellDataOffset = ae ? 0x68 : 0x60;

	// A: the drop's deleting destructor call, `mov rax,[rdi]; mov edx,1; mov rcx,rdi; call [rax]` (rdi = cell).
	const auto dropSite = REL::RelocationID(20027, 20461).address() + REL::Relocate(0xBF, 0xC1);
	constexpr std::array<std::uint8_t, 13> dropBytes{ 0x48, 0x8B, 0x07, 0xBA, 0x01, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xCF, 0xFF, 0x10 };
	// B: BackgroundProcessThread's task run, `mov rax,[rdi]; mov rcx,rdi; call [rax+0x28]` (rdi = task).
	const auto runSite = REL::RelocationID(12902, 13049).address() + REL::Relocate(0xFA, 0x1AA);
	constexpr std::array<std::uint8_t, 9> runBytes{ 0x48, 0x8B, 0x07, 0x48, 0x8B, 0xCF, 0xFF, 0x50, 0x28 };
	// C: the destructor's exterior data release, a call to SE 18447 (ClearData) / AE 19300.
	const auto dataSite = REL::RelocationID(18446, 18877).address() + REL::Relocate(0x180, 0x1B6);
	const auto dataTarget = REL::RelocationID(18447, 19300).address();

	if (!REL::verify_code(dropSite, dropBytes) || !REL::verify_code(runSite, runBytes) || !VerifyCall(dataSite, dataTarget)) {
		logger::warn("[Engine Fixes] {} not applied: unexpected code at the cell drop, the loader's task run or the cell destructor (another mod or an unverified runtime)", GetName());
		return;
	}

	for (auto& slot : g_slots)
		slot.store(kIdle, std::memory_order_relaxed);
	g_mainThread = GetCurrentThreadId();

	auto& trampoline = SKSE::GetTrampoline();
	// B first: nothing is deferred before the loader publishes its runs. `mov rcx,rdi; call RunTask; nop`.
	constexpr std::array<std::uint8_t, 3> movRcxRdi{ 0x48, 0x8B, 0xCF };
	REL::safe_write(runSite, movRcxRdi.data(), movRcxRdi.size());
	trampoline.write_call<5>(runSite + 3, &RunTask);
	REL::safe_fill(runSite + 8, 0x90, 1);

	if (ae)
		stl::write_thunk_call<ReleaseExteriorDataAE>(dataSite);
	else
		stl::write_thunk_call<ClearDataSE>(dataSite);

	// A: `mov rcx,rdi; call DropCell; nop x5`.
	REL::safe_write(dropSite, movRcxRdi.data(), movRcxRdi.size());
	trampoline.write_call<5>(dropSite + 3, &DropCell);
	REL::safe_fill(dropSite + 8, 0x90, 5);

	logger::info("[Engine Fixes] {}: purged cells' memory waits for the background loader's task in flight ", GetName());

	::Testing::RegisterExitReport([] {
		std::scoped_lock lock(g_pendingLock);
		const auto pendingAtExit = g_pending.size();
		const auto bytesAtExit = g_pendingBytes;
		DrainLocked();  // whatever no running task can hold, so a leak shows as what stays
		::Testing::SetReport("cell_free_defer", { { "drops", g_drops.load() }, { "immediate", g_immediate.load() }, { "deferred", g_deferred.load() },
													{ "freed_late", g_freedLate.load() }, { "pending_at_exit", pendingAtExit }, { "deferred_bytes_at_exit", bytesAtExit },
													{ "pending_after_drain", g_pending.size() }, { "deferred_bytes_after_drain", g_pendingBytes }, { "pending_max", g_pendingMax },
													{ "peak_deferred_bytes", g_pendingBytesMax }, { "max_wait_ms", g_maxWaitMs }, { "off_main", g_offMain.load() },
													{ "temporary", g_temporary.load() }, { "slot_overflow", g_slotOverflow.load() } });
	});
}
