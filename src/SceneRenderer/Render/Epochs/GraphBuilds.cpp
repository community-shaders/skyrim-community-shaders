// DCLF's epoch graph builds. After a structural change the render thread asks for builds, and the build lane makes them from the newest
// build state. Finished ones are staged at a poll. Once none is pending, the snapshot builder records on the staged graphs, and the
// Begin that adopts its snapshot attaches them. Until then frames keep the attached graphs. An epoch's first build attaches when staged.

#include "RenderGraph/BuildManager.h"
#include "SceneRenderer/Render/Epochs/BuildState.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Internal.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <span>
#include <utility>

namespace SceneRenderer
{
	namespace
	{
		bool SameBuild(const Draws::BuildState& a_left, const Draws::BuildState& a_right)
		{
			return a_left.conditions == a_right.conditions && a_left.main == a_right.main && a_left.mainViews == a_right.mainViews &&
			       a_left.views == a_right.views && a_left.shadow == a_right.shadow && a_left.shadowSlots == a_right.shadowSlots &&
			       a_left.passStates == a_right.passStates;
		}

		bool AnyDclfGraph(org::GraphHost& a_host)
		{
			for (std::uint32_t segment = 0; segment < static_cast<std::uint32_t>(RenderGraphRuntime::Segment::Count); ++segment)
				if (SceneRenderer::IsDclfSegment(static_cast<RenderGraphRuntime::Segment>(segment)) &&
					org::host::Graph(a_host, RenderGraphRuntime::EpochOf(static_cast<RenderGraphRuntime::Segment>(segment))))
					return true;
			return false;
		}

		/** @brief Epochs are segment values. */
		bool AnyDclfEpoch(std::span<const std::uint32_t> a_epochs)
		{
			for (const auto epoch : a_epochs)
				if (epoch < static_cast<std::uint32_t>(RenderGraphRuntime::Segment::Count) &&
					SceneRenderer::IsDclfSegment(static_cast<RenderGraphRuntime::Segment>(epoch)))
					return true;
			return false;
		}
	}

	std::shared_ptr<const Draws::BuildState> IndirectDraws::Impl::CurrentBuildState()
	{
		// All that a build reads and the render thread changes, so the serial moves only on a change.
		Draws::BuildState next;
		next.conditions = Draws::RequestedGraphConditions();
		const auto& main = AheadMain();
		next.main = main;
		if (main)
			for (std::size_t v = 0; v < next.mainViews.size(); ++v)
				next.mainViews[v] = main->views[v].lock();
		for (const auto& slot : ViewSlots()) {
			const auto& view = View(slot.view).resources;
			if (!view)
				continue;
			auto& out = next.views[ViewIndex(slot.view)];
			out.resources = view;
			// Until the frame adopts the new main resources (AdoptPendingMain).
			out.main = pendingResources && view->main == resources ? pendingResources : view->main;
			out.target = view->target;
			out.depth = view->depth;
			out.frameBuffers = view->frameBuffers.Load();
			out.width = view->width;
			out.height = view->height;
		}
		next.shadow = shadowEngine->shadow;
		next.shadowSlots = shadowEngine->SlotBuffers();
		if (const auto& sceneBuffers = main && main->scene ? main->scene : scene)
			next.passStates = sceneBuffers->passStates;
		buildState = Draws::BuildStates::Next(buildState, std::move(next), SameBuild);
		return buildState;
	}

	void IndirectDraws::Impl::SettleBuildState()
	{
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		const auto state = CurrentBuildState();
		// While a build is pending, the staged or attached graphs are the old ones.
		const auto settled = Draws::BuildStateInputs().Settle(state->serial, AnyDclfGraph(*host), [] { return RenderGraphRuntime::Get().Builds()->Settled(); });
		if (settled == Draws::BuildStates::Settled::None)
			return;
		// The first builds attach when they are staged.
		if (settled == Draws::BuildStates::Settled::BuiltAndAttached)
			Draws::PublishAttachedBuildState(state);
		// Even when nothing else moved, since the builder holds its make until this serial is built.
		PostRevisionInputs();
		(void)SnapshotPump();
		snapshotInputsMoved.store(true, std::memory_order_release);
		WakeSnapshotBuilder();
	}

	void IndirectDraws::Impl::RegisterGraphBuilds()
	{
		auto& runtime = RenderGraphRuntime::Get();
		auto* builds = runtime.IsActive() ? runtime.Builds() : nullptr;
		if (graphBuildsRegistered || !builds)
			return;
		graphBuildsRegistered = true;
		// Taken at a build's hand-out on the render thread, and its extensions make their passes from it.
		builds->SetBuildInput([this]() -> std::shared_ptr<const void> { return CurrentBuildState(); });
		// Any poll may stage DCLF's epochs.
		builds->SetPollListener([this](std::span<const std::uint32_t> a_changed) {
			SettleBuildState();
			// The builder records on the new staged generations.
			if (AnyDclfEpoch(a_changed))
				PostRevisionInputs();
		});
		logger::info("[DCLF] graph builds: on the build manager's lane from the build state; staged, and attached with a snapshot at a Begin");
	}
}
