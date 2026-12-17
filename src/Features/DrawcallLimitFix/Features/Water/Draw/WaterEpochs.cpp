// DCLF's water at the main pass's mask and water batches: one deferred range each of what this frame's colour commit culled
// (Core/Render/Passes/DeferredRanges.cpp), range 0 the mask and range 1 the surface. WaterBatches.cpp reaches them first at each batch.
// - By default the water family's anchor pass draws them in the stage that holds the batch (deferred+water, under water the sun
//   stage's surface), as the CPU-driven pipeline always does: the batch takes the range (Draws::TakeGpuRange) for its run.
// - With CS_DCLF_WATER_STAGE=0, a GPU-driven frame submits them as DCLF's water.mask and water.surface epochs, which share
//   main.colour's shape, and the recipe ends CS's open stage just before each and opens the next (RecipeTable.h: water, post-water,
//   sun water). The batch draws the water DCLF does not claim right after its epoch.
// - Geometry group 10's batch, just before the water batch, reaches neither. Its water (the wading surface) is the water family's, before DCLF's surface.

// Main/Resources.h first: volk must precede every Vulkan header of the translation unit.
#include "Features/DrawcallLimitFix/Core/Render/Main/Resources.h"
#include "Features/DrawcallLimitFix/Core/Extensions/DeferredRanges.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Triggers.h"
#include "Features/DrawcallLimitFix/Core/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Core/Render/Passes/DeferredRanges.h"
#include "Features/DrawcallLimitFix/Core/Render/Revision/Epochs.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"

#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/FrameAnchors.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace DCLF::Features::Water::Indirect
{
	namespace
	{
		struct WaterEpochSite
		{
			std::string_view epochId;
			std::string_view triggerId;
			Api::TriggerId trigger;
			std::uint32_t epoch = Draws::kNoEpoch;  // resolved at the first batch, after InstallFeatures
			bool resolved = false;
		};
		// The mask's and the surface's, by View.
		std::array<WaterEpochSite, 2> waterEpochSites{ { { "water.mask", "water.mask-batch" }, { "water.surface", "water.surface-batch" } } };

		WaterEpochSite& WaterSiteOf(View a_view) { return waterEpochSites[a_view == View::Mask ? 0 : 1]; }

		std::uint32_t WaterEpochOfSite(WaterEpochSite& a_site)
		{
			if (!std::exchange(a_site.resolved, true))
				a_site.epoch = Draws::EpochById(a_site.epochId);
			return a_site.epoch;
		}

		bool EpochsScheduled() { return !::RenderGraph::Frame::Recipes::WaterInDeferredStage(); }

		void WaterEpochReportLines(std::string& a_text)
		{
			if (!EpochsScheduled()) {
				a_text += Draws::TakeGpuRangeReport();
				return;
			}
			const auto unchosen = Draws::TakeDeferredRunsWithoutChoice();
			for (auto& site : waterEpochSites) {
				const std::uint32_t epoch = WaterEpochOfSite(site);
				if (epoch == Draws::kNoEpoch || Draws::EpochTraitsOf(epoch).dormant)
					continue;
				const auto f = IndirectDraws::Get().TakeSharedEpochStats(epoch);
				a_text += fmt::format("[DCLF] {} epoch: reached {} frames, {} submitted; not submitted: {} without this frame's colour epoch, {} without a recording{}, "
									  "{} with no water member, {} failed{}\n",
					site.epochId, f.reached, f.epochs, f.noSharedPayload, f.noRecording, f.noRecording ? " <- NO WATER RECORDING" : "", f.empty, f.failed,
					f.failed ? " <- EPOCH FAILED" : "");
			}
			if (unchosen)
				a_text += fmt::format("[DCLF] water epochs: {} runs found no target set chosen by their commit and drew no water <- DEFERRED TARGETS\n", unchosen);
		}
	}

	void RegisterEpochs(Api::InstallContext& a_context)
	{
		// Without the epochs the schedule has no water triggers either.
		if (EpochsScheduled())
			for (auto& site : waterEpochSites)
				site.trigger = a_context.FindTrigger(site.triggerId);
		a_context.RegisterReportLines({ .name = "water epochs", .point = Api::ReportPoint::AsyncWorkForward, .text = &WaterEpochReportLines });
	}

	bool MaskBatchWanted()
	{
		if (!FrameAnchors::IsRenderOwner())
			return false;
		if (!EpochsScheduled())
			return Extensions::DeferredRanges()[0].taken;
		auto& site = WaterSiteOf(View::Mask);
		const std::uint32_t epoch = WaterEpochOfSite(site);
		return site.trigger && epoch != Draws::kNoEpoch && !Draws::EpochTraitsOf(epoch).dormant;
	}

	void ReachBatch(View a_view, ClaimedWater& a_claimed, std::vector<std::shared_ptr<const void>>& a_owners)
	{
		a_claimed = {};
		if (!FrameAnchors::IsRenderOwner())
			return;
		const std::uint32_t range = a_view == View::Mask ? 0u : 1u;
		// A CPU-driven frame draws claimed water in the water family's anchor pass, so the stage needs no epoch of its own.
		if (void* run = Draws::TakeCpuRange(range, a_claimed.variant)) {
			a_claimed.cpuRun = run;
			return;
		}
		if (!EpochsScheduled()) {
			DCLF_ZONE("CS.DCLF.Water.TakeRange");
			std::shared_ptr<const void> owners;
			a_claimed.gpuRange = Draws::TakeGpuRange(range, a_claimed.variant, owners);
			if (a_claimed.gpuRange) {
				a_owners.push_back(std::move(owners));
				a_owners.push_back(a_claimed.gpuRange);
			}
			return;
		}
		auto& site = WaterSiteOf(a_view);
		const std::uint32_t epoch = WaterEpochOfSite(site);
		if (!site.trigger || epoch == Draws::kNoEpoch)
			return;
		DCLF_ZONE("CS.DCLF.Water.Epoch");
		Extensions::TriggerScope trigger(site.trigger);
		(void)Draws::SubmitDeferredEpoch(epoch, range);
	}
}
