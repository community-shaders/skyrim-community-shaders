#pragma once

// Render thread. Features include this header directly, so it must stay self-contained.

#include "SceneRenderer/Api/SceneResources.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/TableFamilies.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Readback/Readbacks.h"
#include "SceneRenderer/Render/Resources/DrawIds.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include "RenderGraph/ComputeProgram.h"
#include <ORGModuleServices/ContentOwners.h>
#include <ORGModuleServices/GrowableBufferTypes.h>
#include <Resources/Buffers/Buffer.h>

#include <ORGModuleServices/Async/PublishedValue.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer::Draws
{
	struct IndexPool;

	/** @brief The scene's GPU tables, shared by every epoch. */
	struct SceneBuffers
	{
		// The second vertex stream the passes bind, null without one.
		Versioned vertexStream;
		// Kept current by every commit that draws from it.
		std::shared_ptr<IndexPool> pool;
		// The Z-prepass's IDs and the foliage visibility path's buffers, null without the path.
		::RenderGraph::Frame::DeclaredTexture2D drawIds;
		std::shared_ptr<const FoliageBuffers> foliage;
		// In registration order, held as long as these tables.
		std::vector<Api::SceneResourcesState> sceneResources;
		// In registration order. Null when a pass has no setup or is not added.
		std::vector<std::shared_ptr<const void>> passStates;
		// Every version is zero-filled, so the decoder restarts with the first batch of a version it has not followed.
		Versioned visibilityEvents, visibilityRootReported, visibilityObjectReported;
		std::array<org::services::FilledVersion, 2> visibilityReportedFollowed;
		std::shared_ptr<const ComputeProgram> visibilityEventsProgram;
		std::shared_ptr<VisibilityReadback> visibilityReadback;
		// Read on the graph host's thread.
		std::array<org::async::PublishedValue<const FamilyPipelines>, Extensions::kDrawFamilies> familyPipelines;
		// Owners of the descriptors these tables' rows name. Executions hold them.
		org::services::ContentOwners content;
		// The frame values' built-in row sets (FrameValueBuffer order), scattered into each frame.
		std::array<Versioned, 5> frameValues;
		std::vector<Versioned> framePools;
		// What the uploads to them are staged in (FrameValueStaging).
		Versioned frameStaging;
	};

	/** @brief The root states' family, or null. Its objectRow gives each object's root slot. */
	inline const Extensions::TableFamilyColumns* RootFamilyOf(const SceneTables& a_tables)
	{
		return a_tables.families.Find(Api::RootStatesFamily());
	}

	/** @brief 0 when unbound. */
	inline std::uint32_t CullBindingIndex(Api::CullBindingSlot a_slot, const SceneBuffers& a_scene, std::uint32_t a_frame, const NamedVersions& a_adopted)
	{
		const auto select = Extensions::SelectCullBinding(a_slot, a_scene, a_frame, &a_adopted);
		if (select.versioned && *select.versioned)
			return a_adopted.Of(**select.versioned).srvIndex;
		if (select.buffer && *select.buffer)
			return (*select.buffer)->GetSRVInfo(0).slot.index;
		return select.srv;
	}

	/** @brief Whether the root states' rows are bound and hold the tables' roots. */
	inline bool RootRowsCurrent(const SceneBuffers& a_scene)
	{
		const auto select = Extensions::SelectCullBinding(Api::CullBindingSlot::RootRows, a_scene);
		return select.versioned && *select.versioned && select.rows;
	}

	/** @brief Sends sorted word indices as runs a_send(first, count), merging gaps up to kWordRunGap. */
	constexpr std::uint32_t kWordRunGap = 32;
	template <class Send>
	void SendWordRuns(const std::vector<std::uint32_t>& a_sorted, Send&& a_send)
	{
		for (std::size_t i = 0; i < a_sorted.size();) {
			const std::uint32_t first = a_sorted[i];
			std::uint32_t lastIndex = first;
			while (++i < a_sorted.size() && a_sorted[i] - lastIndex <= kWordRunGap)
				lastIndex = a_sorted[i];
			a_send(first, lastIndex - first + 1);
		}
	}
}
