// From the culling counts to the requirement of the scene's buffer set.

#include "SceneRenderer/Render/Readback/FoliageDemand.h"
#include "SceneRenderer/Gpu/PooledBackings.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Resources/FoliageLayout.h"
#include "Snapshot/Publication.h"

namespace SceneRenderer::Draws
{
	void FoliageDemand::Note(std::uint32_t a_wanted)
	{
		constexpr std::uint64_t kGroupBytes = std::uint64_t(FoliageLayout::kPoseGroupVertices) * FoliageLayout::kPosedBytes;
		const auto fits = [](std::uint32_t a_groups) { return PooledBackings::RoomFor(a_groups * kGroupBytes); };
		if (!demand.Note(a_wanted, Snapshot::LoadEpoch(), FoliageLayout::kPoseGroups, fits))
			return;
		groups.store(demand.groups, std::memory_order_relaxed);
		logger::info("[DCLF] posed foliage: room for {} pose groups ({:.0f} MB) asked for; the last frame wanted {}", demand.groups,
			double(demand.groups) * double(kGroupBytes) / 1048576.0, a_wanted);
	}
}
