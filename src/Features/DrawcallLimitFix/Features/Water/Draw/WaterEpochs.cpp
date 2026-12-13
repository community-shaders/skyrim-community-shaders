// The water's two DCLF epochs: water.mask at the main pass's mask batch and water.surface at its water batch. Each shares main.colour's
// shape and draws one deferred range of what this frame's colour commit culled (Core/Render/Passes/DeferredRanges.cpp).
// - WaterBatches.cpp triggers them. It submits a batch's epoch first and draws the water DCLF does not claim right after it.
// - The recipe ends CS's open stage just before each epoch and opens the next (RecipeTable.h: water, post-water, sun water).
// - Geometry group 10's batch, just before the water batch, triggers no epoch. Its water (the wading surface) is the water family's, before DCLF's surface.

// Main/Resources.h first: volk must precede every Vulkan header of the translation unit.
#include "Features/DrawcallLimitFix/Core/Render/Main/Resources.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Triggers.h"
#include "Features/DrawcallLimitFix/Core/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Core/Render/Passes/DeferredRanges.h"
#include "Features/DrawcallLimitFix/Core/Render/Revision/Epochs.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"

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

		void WaterEpochReportLines(std::string& a_text)
		{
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
		for (auto& site : waterEpochSites)
			site.trigger = a_context.FindTrigger(site.triggerId);
		a_context.RegisterReportLines({ .name = "water epochs", .point = Api::ReportPoint::AsyncWorkForward, .text = &WaterEpochReportLines });
	}

	bool MaskBatchWanted()
	{
		if (!FrameAnchors::IsRenderOwner())
			return false;
		auto& site = WaterSiteOf(View::Mask);
		const std::uint32_t epoch = WaterEpochOfSite(site);
		return site.trigger && epoch != Draws::kNoEpoch && !Draws::EpochTraitsOf(epoch).dormant;
	}

	void ReachBatch(View a_view, void*& a_cpuRun, std::uint32_t& a_cpuVariant)
	{
		a_cpuRun = nullptr;
		if (!FrameAnchors::IsRenderOwner())
			return;
		// A CPU-driven frame draws claimed water in the water family's anchor pass, so the stage needs no epoch of its own.
		std::uint32_t variant = 0;
		if (void* run = Draws::TakeCpuRange(a_view == View::Mask ? 0u : 1u, variant)) {
			a_cpuRun = run;
			a_cpuVariant = variant;
			return;
		}
		auto& site = WaterSiteOf(a_view);
		const std::uint32_t epoch = WaterEpochOfSite(site);
		if (!site.trigger || epoch == Draws::kNoEpoch)
			return;
		DCLF_ZONE("CS.DCLF.Water.Epoch");
		Extensions::TriggerScope trigger(site.trigger);
		(void)Draws::SubmitDeferredEpoch(epoch, a_view == View::Mask ? 0u : 1u);
	}
}
