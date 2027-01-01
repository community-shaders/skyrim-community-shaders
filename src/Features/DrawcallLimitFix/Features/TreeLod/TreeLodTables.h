#pragma once

#include "RenderGraph/BufferRef.h"

#include "Features/DrawcallLimitFix/Features/TreeLod/TreeInstancesLayout.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLod.h"
#include "SceneRenderer/Render/Payload/Versioned.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/ComputeProgram.h"
#include <ORGModuleServices/GrowableBufferTypes.h>
#include <Resources/Buffers/Buffer.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>

namespace SceneRenderer::Draws
{
	struct SceneBuffers;
}

namespace DCLF::Features::TreeLod
{
	// One thread per instance in phase 1, or per retest entry in phase 2.
	inline constexpr const char* kTreeLodCullShader = "DrawcallLimitFix/Features/TreeLod/TreeLodCullCS.hlsl";
	inline constexpr std::uint32_t kTreeLodCullGroup = 64;
	struct TreeLodCullConstants
	{
		std::uint32_t shapesIndex = 0, instancesIndex = 0, visibleIndex = 0, latchIndex = 0, latchOffset = 0, drawIndex = 0;
		std::uint32_t phase = 0;
		std::uint32_t retestOffset = 0;  // bytes into the visible list
		std::uint32_t hzbIndex = 0, hzbSizePacked = 0, hzbMips = 0, padding = 0;
	};
	inline constexpr std::uint32_t kTreeLodCullConstantWords = sizeof(TreeLodCullConstants) / 4;

	/**
	 * @brief Tree LOD's tables, read by buffer view ref in the vertex stage. Made once at setup.
	 * Null without the cull program or the buffer view refs, and nobody draws tree LOD then.
	 */
	struct TreeLodTables
	{
		Draws::Versioned shapes, instances, meshes, visible;
		std::array<org::services::FilledVersion, 3> filled;  // shapes, instances, meshes
		std::shared_ptr<org::Buffer> draw;
		RenderGraph::BufferRef drawRef;
		std::shared_ptr<const ComputeProgram> cull;
		std::atomic<bool> growing{ false };        // the last commit's content did not fit, and the capacity asked for has not come yet
		std::uint64_t uploads = 0, slotsSent = 0;  // since the last report
		std::uint32_t missedCommits = 0;           // depth commits that left a hole, each a warning up to a limit
		// The last depth commit's draw row. A trees view's faces reuse the tables with their own lists.
		TreeInstances::DrawRow row{};
	};

	inline constexpr std::uint32_t kShapeSlotsInput = 0, kMeshSlotsInput = 1, kInputWords = 2;

	/** @brief The tables in a_scene, or null before they are made. */
	TreeLodTables* TablesOf(const Draws::SceneBuffers& a_scene);
	std::shared_ptr<TreeLodTables> SharedTablesOf(const Draws::SceneBuffers& a_scene);
	Api::SceneResourcesId TablesId();

	/**
	 * @brief Binds the frame ticket's tree LOD atlas (TicketPart::TreeLodAtlas) and slot 0's sampler into a_row. False with no texture.
	 * Render thread.
	 */
	bool TreeLodTextureBinding(OwnedRow<TreeInstances::DrawRow>& a_row);

	/** @brief Game half. Whether the last ticket made has a tree LOD atlas. The rendered ticket is the render thread's. */
	bool TreeLodAtlasReady();
}
