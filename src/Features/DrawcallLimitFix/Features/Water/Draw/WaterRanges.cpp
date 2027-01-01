// DCLF's water at the main pass's mask and water batches: a deferred range each of what this frame's colour commit culled, range 0 the mask and
// range 1 the surface. WaterBatches.cpp reaches them first at each batch, and the water family's anchor pass draws the range in the stage that
// holds the batch: deferred+water, or under water the sun stage for the surface. The wading surface (geometry group 10) comes before both.

#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Passes/DeferredRanges.h"
#include "Utils/Zones.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>
#include <string>
#include <utility>

namespace DCLF::Features::Water::Indirect
{
	void RegisterReport(Api::InstallContext& a_context)
	{
		a_context.RegisterReportLines({ .name = "water ranges", .text = [](std::string& a_text) { a_text += Draws::TakeGpuRangeReport(); } });
	}

	void ReachBatch(View a_view, ClaimedWater& a_claimed, std::vector<std::shared_ptr<const void>>& a_owners)
	{
		a_claimed = {};
		const std::uint32_t range = a_view == View::Mask ? 0u : 1u;
		if (auto* run = Draws::TakeCpuRange(range, a_claimed.variant)) {
			a_claimed.cpuRun = run;
			return;
		}
		DCLF_ZONE("CS.DCLF.Water.TakeRange");
		std::shared_ptr<const void> owners;
		a_claimed.gpuRange = Draws::TakeGpuRange(range, a_claimed.variant, owners);
		if (a_claimed.gpuRange) {
			a_owners.push_back(std::move(owners));
			a_owners.push_back(a_claimed.gpuRange);
		}
	}
}
