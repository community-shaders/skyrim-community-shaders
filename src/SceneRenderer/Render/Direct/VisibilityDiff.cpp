// A CPU frame's visibility report: what changed in the verdicts since the last one.

#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Direct/StampTable.h"
#include "SceneRenderer/Render/Readback/Readbacks.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "Utils/Zones.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace SceneRenderer::Direct
{
	namespace
	{
		/** @brief One diff runs at a time. A frame that finds one running is skipped, and the next reports its changes. */
		struct VisibilityDiff
		{
			std::atomic<bool> running{ false };
			std::vector<std::uint32_t> objectReported;                   // kReportedValid | the bits last reported
			std::vector<std::pair<std::uint32_t, std::uint32_t>> roots;  // the generation and the bits last reported
		};
		VisibilityDiff visibilityDiff;
		constexpr std::uint32_t kReportedValid = 1u << 31;
		// The frame the reported verdicts start again from, with kResetAsked, until a diff has done it. A frame may end without a diff.
		constexpr std::uint64_t kResetAsked = 1ull << 32;
		std::atomic<std::uint64_t> visibilityResetFrame{ 0 };

		void DiffRoots(const CullFrame& a_frame, VisibilityDiff& a_diff, std::vector<Draws::VisibilityEvent>& a_events)
		{
			const std::size_t roots = std::min(a_frame.rootWords.size(), a_frame.rootGenerations.size());
			if (a_diff.roots.size() < roots)
				a_diff.roots.resize(roots, { 0u, 0u });
			for (std::uint32_t r = 0; r < roots; ++r) {
				const std::uint32_t generation = a_frame.rootGenerations[r];
				const std::uint32_t word = a_frame.rootWords[r];
				if (!(word & kRootListed) || generation == 0)
					continue;
				const std::uint32_t bits = (word & kRootUpdated) ? (Draws::kVisibilityBitVerdict | ((word & kRootInView) ? Draws::kVisibilityBitVisible : 0u)) : 0u;
				auto& last = a_diff.roots[r];
				const std::uint32_t lastBits = last.first == generation ? last.second : 0u;
				if (lastBits != bits)
					a_events.push_back({ r, generation, Draws::kVisibilityKindRoot, bits });
				last = { generation, bits };
			}
		}

		void DiffObjects(const CullFrame& a_frame, std::size_t a_objects, VisibilityDiff& a_diff, std::vector<Draws::VisibilityEvent>& a_events)
		{
			if (a_diff.objectReported.size() < a_objects)
				a_diff.objectReported.resize(a_objects, 0u);
			const std::uint32_t stamp = a_frame.stamp & Draws::kFrustumStampMask;
			for (std::uint32_t o = 0; o < a_objects; ++o) {
				const std::uint32_t word = frustumStamps.Load(o);
				const bool stamped = (word & Draws::kFrustumStampMask) == stamp;
				const std::uint32_t bits = stamped ? ((word & Draws::kFrustumFadeHidden) ? Draws::kVisibilityBitFadeHidden : Draws::kVisibilityBitVisible) : 0u;
				auto& last = a_diff.objectReported[o];
				const std::uint32_t lastBits = (last & kReportedValid) ? (last & ~kReportedValid) : 0u;
				if (lastBits != bits)
					a_events.push_back({ o, 0u, Draws::kVisibilityKindObject, bits });
				last = kReportedValid | bits;
			}
		}
	}

	void RestartVisibilityReports(std::uint32_t a_sceneFrame)
	{
		visibilityResetFrame.store(kResetAsked | a_sceneFrame, std::memory_order_release);
	}

	void DiffVisibility(const CullFrame& a_frame)
	{
		DCLF_ZONE("CS.DCLF.Cpu.DiffVisibility");
		auto& diff = visibilityDiff;
		if (bool idle = false; !diff.running.compare_exchange_strong(idle, true, std::memory_order_acq_rel))
			return;
		auto* batch = new Draws::VisibilityReadback::Batch();
		batch->frame = a_frame.sceneFrame;
		// A frame from before the reset leaves it to a later one.
		std::uint64_t reset = visibilityResetFrame.load(std::memory_order_acquire);
		batch->reset = reset && static_cast<std::int32_t>(a_frame.sceneFrame - static_cast<std::uint32_t>(reset)) >= 0;
		if (batch->reset)
			visibilityResetFrame.compare_exchange_strong(reset, 0, std::memory_order_acq_rel);
		batch->tables = a_frame.tables;
		batch->retirement = a_frame.retirement;
		batch->entryRoots = a_frame.entryRoots;
		if (batch->reset) {
			diff.objectReported.clear();
			diff.roots.clear();
		}
		DiffRoots(a_frame, diff, batch->events);
		DiffObjects(a_frame, a_frame.tables ? a_frame.tables->objects.size() : 0u, diff, batch->events);
		// Posted before the next diff can run, so the lane gets the diffs in the order they were made.
		Draws::PostCpuVisibility(batch);
		diff.running.store(false, std::memory_order_release);
	}
}
