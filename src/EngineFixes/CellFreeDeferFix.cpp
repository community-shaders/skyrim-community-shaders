#include "CellFreeDeferFix.h"

#include "EngineFixes/DeferredFrees.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <atomic>
#include <memory>
#include <utility>

namespace
{
	constexpr std::size_t kPendingWarning = 1024;

	std::ptrdiff_t g_cellDataOffset = 0;               // TESObjectCELL::cellData: 0x60 on SE, 0x68 on AE
	constexpr std::ptrdiff_t kCellFlagsOffset = 0x40;  // cellFlags; bit 0 is kInterior

	/** @brief This fix's own epochs, where a pin is one task of the loader thread. */
	struct LoaderTasks : org::async::NoPinStops
	{};
	using LoaderEpochs = org::async::BasicReaderEpochs<LoaderTasks>;

	/** @brief The cell whose destructor DropCell is running without the free, and the exterior data block kept from it. */
	thread_local std::uintptr_t t_droppingCell = 0;
	thread_local void* t_keptData = nullptr;

	struct Pending
	{
		Pending* next;
		std::uint64_t freeAt;
		void* cell;
		void* data;
	};

	// Dropped by the grid purge, on the main thread or on CS's simulation lane when it runs the game's update.
	EngineFixes::DeferredFrees<Pending, LoaderTasks> g_pending;
	std::atomic<std::size_t> g_pendingCount{ 0 };
	std::atomic<bool> g_warnedPending{ false };

	/** @brief Frees the blocks no running loader task can still hold: a task finds a cell only in cellMap, which the drop took it out of. */
	void Drain()
	{
		g_pending.Drain([](const Pending& a_entry) {
			g_pendingCount.fetch_sub(1, std::memory_order_relaxed);
			if (a_entry.data)
				RE::free(a_entry.data);
			RE::free(a_entry.cell);
		});
	}

	/**
	 * @brief Patch site B, the loader thread's task run (`task->vtbl[5](task)` in BackgroundProcessThread's loop). The epoch is published
	 * before the run can read cellMap.
	 */
	bool RunTask(void* a_task)
	{
		using Run = bool (*)(void*);
		const auto run = (*reinterpret_cast<Run**>(a_task))[5];
		const LoaderEpochs::Pin pin;
		return run(a_task);
	}

	/**
	 * @brief Patch site A, the drop's `cell->vtbl[0](cell, 1)`, after the cell left cellMap. A kTemporary cell is not covered: its destructor
	 * empties the table without the cell's lock, which a walker may hold. Only a defining record with flag 0x4000 makes such a cell.
	 */
	void DropCell(void* a_cell)
	{
		const auto deletingDtor = **reinterpret_cast<void (***)(void*, std::uint32_t)>(a_cell);
		Drain();
		// After the unlink: a run that pins this epoch or a later one can't find the cell.
		const auto freeAt = LoaderEpochs::Advance();
		if (LoaderEpochs::Oldest() >= freeAt) {
			deletingDtor(a_cell, 1);
			return;
		}
		t_droppingCell = reinterpret_cast<std::uintptr_t>(a_cell);
		t_keptData = nullptr;
		deletingDtor(a_cell, 0);  // the destructor, unchanged; the exterior data hook keeps that block
		std::unique_ptr<Pending> entry(new Pending{ nullptr, freeAt, a_cell, t_keptData });
		t_droppingCell = 0;
		t_keptData = nullptr;
		// Counted before the push: another thread may free the entry as soon as it is on the stack.
		const auto count = g_pendingCount.fetch_add(1, std::memory_order_relaxed) + 1;
		g_pending.Push(std::move(entry));
		if (count > kPendingWarning && !g_warnedPending.exchange(true, std::memory_order_relaxed))
			logger::warn("[Engine Fixes] Cell Free Defer: {} purged cells wait for a background loader task that began before them", count);
	}

	/** @brief Patch site C (AE): the destructor's `AE 19300(cellData, 1)`. Without the flag it frees the contents and keeps the block. */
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
	 * The dropped cell's data is taken out first, and its contents freed (SE 18437) where ClearData would have.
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
}

EngineFix::Result CellFreeDeferFix::Install()
{
	const bool ae = REL::Module::IsAE();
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

	if (!REL::verify_code(dropSite, dropBytes) || !REL::verify_code(runSite, runBytes) || !Util::VersionedRelocation::IsCallTo(dataSite, dataTarget))
		return Refuse("unexpected code at the cell drop, the loader's task run or the cell destructor; another mod changed it");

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

	return Result::Applied;
}
