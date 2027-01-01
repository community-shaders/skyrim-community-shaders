#include "CullQueueOverflowFix.h"

#include "Utils/Logging.h"

namespace
{
	// Other threads can each pop one entry between the check and the append: at most the engine's 32 job threads plus the walking thread.
	constexpr std::uint32_t ReservedEntries = 64;

	constexpr std::int32_t NoAlphaGroup = -1;

	bool IsQueueNearlyFull(const RE::BSCullingProcess& process)
	{
		const auto& freeEntries = process.cullQueue.free;
		// Read start first: a concurrent pop then only makes the count too high by the entries just popped.
		const std::uint32_t start = freeEntries.start;
		return freeEntries.end - start < ReservedEntries;
	}
}

EngineFix::Result CullQueueOverflowFix::Install()
{
	stl::write_vfunc<0x18, AppendVirtual<RE::BSCullingProcess>>(RE::VTABLE_BSCullingProcess[0]);
	stl::write_vfunc<0x18, AppendVirtual<RE::BSParabolicCullingProcess>>(RE::VTABLE_BSParabolicCullingProcess[0]);
	return Result::Applied;
}

template <class Process>
void CullQueueOverflowFix::AppendVirtual<Process>::thunk(RE::BSCullingProcess* process, RE::BSGeometry& geometry, std::int32_t alphaGroupIndex)
{
	const bool usesQueue = alphaGroupIndex != NoAlphaGroup || process->isGroupingAlphas;
	if (usesQueue && IsQueueNearlyFull(*process)) {
		static Util::OnceFlag warned;
		if (warned.First())
			logger::warn("[Engine Fixes] Culling queue full, extra ordered geometry renders unsorted");
		process->AppendNonAccum(geometry, process->alphaGroupStopIndex);
		return;
	}
	func(process, geometry, alphaGroupIndex);
}
