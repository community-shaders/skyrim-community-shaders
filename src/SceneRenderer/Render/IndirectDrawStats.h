#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Scene/Model/Records.h"

namespace SceneRenderer
{
	/** @brief The count words that must stay 0, summed. */
	struct CountedFaults
	{
		// Colour draws dropped: no bucket for their set index, or the bucket was full.
		std::uint64_t unplannedDraws = 0, bucketOverflow = 0;
		std::uint64_t deferredDropped = 0;            // deferred range draws dropped for want of a bucket or room
		std::uint64_t foliageBadIds = 0;              // pixels that name no draw or vertex
		std::array<std::uint32_t, 4> foliageBadId{};  // one of them: its words, the draws numbered, the vertices of its draw
	};

	/** @brief The main epochs' counters, per report interval unless noted. */
	struct IndirectDrawStats
	{
		std::uint32_t epochs = 0;
		std::uint32_t drawn = 0;     // last epoch
		std::uint32_t records = 0;   // binding records built, last epoch
		std::uint32_t notReady = 0;  // epochs skipped (mirrors, targets or pipelines not ready)
		// Frame textures (t16 up) a record reads that were not bound at the commit, last epoch.
		std::uint32_t frameTexturesMissing = 0;
		std::array<std::uint64_t, 2> frameTexturesMissingRegisters{};  // as a bit set
		// BuildDraws' count words (GpuLayouts.h) of the newest colour run read back. All 0 while the CPU culls.
		std::array<std::uint32_t, Draws::kCountWords> counts{};
		CountedFaults faults;           // of every colour run read since the last report
		std::uint32_t decalsDrawn = 0;  // submitted to the second colour pass
		// Persistent resident draws. Last epoch, except the resync counts, which run since the start.
		std::uint32_t residentInputs = 0, residentDraws = 0, residentUndrawable = 0;
		std::uint64_t residentEpochs = 0, residentResyncs = 0;
		std::array<std::uint64_t, 3> residentResyncBy{};  // since the start, by reason (MainBuild::UpdateRegionEntries)
		std::uint64_t residentDecalRetakes = 0;           // since the start, decal group counts moved
		std::array<std::uint64_t, 2> residentLastEpoch{};

		void NoteCounts(const std::array<std::uint32_t, Draws::kCountWords>& a_words)
		{
			counts = a_words;
			faults.unplannedDraws += a_words[Draws::kCountUnplannedWord];
			faults.bucketOverflow += a_words[Draws::kCountBucketOverflowWord];
			faults.deferredDropped += a_words[Draws::kCountDeferredDroppedWord];
			faults.foliageBadIds += a_words[Draws::kCountFoliageBadIdsWord];
			if (a_words[Draws::kCountFoliageBadIdsWord])
				std::copy_n(a_words.begin() + Draws::kCountFoliageBadIdWord, faults.foliageBadId.size(), faults.foliageBadId.begin());
		}
	};

	enum class ShadowViewNotReady : std::uint32_t
	{
		Setup,      // no render graph, no Utility shader, or the shadow resources could not be created
		Pipelines,  // no shadow pipeline in the set yet
		Tables,     // the scene phase has not built this frame's tables
		Epoch,      // the epoch itself failed
		Count
	};

	struct ShadowDrawStats
	{
		std::uint32_t views = 0;  // views captured, per report interval
		std::uint32_t viewsDrawn = 0;
		std::uint32_t notReady = 0;  // captured views no epoch drew
		std::array<std::uint32_t, static_cast<std::size_t>(ShadowViewNotReady::Count)> notReadyReasons{};
		// Per render mode at the last epoch. setWaiting counts set members a mode could not draw, which is a defect.
		std::array<std::uint32_t, 3> casters{};
		std::uint64_t setWaiting = 0;
		std::string setWaitingFirst;
		std::uint32_t inputs = 0;             // casters submitted over the modes the last shadow commit used
		std::uint32_t deferredPipelines = 0;  // casters that wait for a shadow pipeline or texture, last commit
		std::uint32_t skippedTexture = 0;     // those of them whose diffuse could not be resolved
		std::uint32_t records = 0;            // material rows, last frame
	};

	inline constexpr std::array<const char*, static_cast<std::size_t>(ShadowViewNotReady::Count)> kShadowNotReadyNames{
		"setup", "pipelines", "tables", "epoch"
	};
}
