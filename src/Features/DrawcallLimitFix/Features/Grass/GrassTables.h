#pragma once

#include "RenderGraph/BufferRef.h"

#include "Features/DrawcallLimitFix/Features/Grass/Grass.h"
#include "Features/DrawcallLimitFix/Features/Grass/GrassLayout.h"
#include "SceneRenderer/Render/Payload/Versioned.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/GraphResources.h"
#include <ORGModuleServices/GrowableBufferTypes.h>
#include <Render/OwnedDescriptorBinding.h>
#include <Resources/Buffers/Buffer.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer::Draws
{
	struct SceneBuffers;
}

namespace DCLF::Features::Grass
{
	// One thread per instance slot in phase 1, or per retest entry in phase 2.
	inline constexpr const char* kGrassCullShader = "DrawcallLimitFix/Features/Grass/GrassCullCS.hlsl";
	inline constexpr std::uint32_t kGrassCullGroup = 64;
	struct GrassCullConstants
	{
		std::uint32_t drawIndex = 0, instancesIndex = 0, ownersIndex = 0, shapesIndex = 0, bucketsIndex = 0, frameIndex = 0, visibleIndex = 0, drawsIndex = 0;
		std::uint32_t latchIndex = 0, latchOffset = 0;
		std::uint32_t phase = 0;
		std::uint32_t retestOffset = 0;  // bytes into the visible list
		std::uint32_t hzbIndex = 0, hzbSizePacked = 0, hzbMips = 0, lightIndex = 0;
	};
	inline constexpr std::uint32_t kGrassCullConstantWords = sizeof(GrassCullConstants) / 4;
	static_assert(kGrassCullConstantWords == 16);

	// One thread per draw slot.
	inline constexpr const char* kGrassArgsShader = "DrawcallLimitFix/Features/Grass/GrassArgsCS.hlsl";
	inline constexpr std::uint32_t kGrassArgsGroup = 64;
	inline constexpr std::uint32_t kArgsPhaseOne = 1, kArgsPhaseTwo = 2;
	struct GrassArgsConstants
	{
		std::uint32_t drawIndex = 0, bucketsIndex = 0, meshesIndex = 0, drawsIndex = 0;
		std::uint32_t mode = 0, drawSlots = 0, padding[2]{};
	};
	inline constexpr std::uint32_t kGrassArgsConstantWords = sizeof(GrassArgsConstants) / 4;
	static_assert(kGrassArgsConstantWords == 8);

	// One thread per place in the light table.
	inline constexpr const char* kGrassLightingShader = "DrawcallLimitFix/Features/Grass/GrassLightingCS.hlsl";
	inline constexpr std::uint32_t kGrassLightingGroup = 64;
	struct GrassLightingConstants
	{
		std::uint32_t frameBuffer = 0, sharedData = 0, featureData = 0;  // OrgResources.hlsli's SHARED handles
		std::uint32_t sharedPadding = 0;                                 // a cbuffer's uint2 does not cross 16 bytes
		RenderGraph::BufferRef record, draw, draws;
		std::uint32_t lightIndex = 0, padding = 0;
	};
	inline constexpr std::uint32_t kGrassLightingConstantWords = sizeof(GrassLightingConstants) / 4;
	static_assert(kGrassLightingConstantWords == 12);

	inline constexpr const char* kGrassIndicesShader = "DrawcallLimitFix/Features/Grass/GrassIndicesCS.hlsl";
	struct GrassIndicesConstants
	{
		std::uint32_t meshesIndex = 0, arenaIndex = 0, drawIndex = 0, padding = 0;
	};
	inline constexpr std::uint32_t kGrassIndicesConstantWords = sizeof(GrassIndicesConstants) / 4;
	static_assert(kGrassIndicesConstantWords == 4);

	/** @brief Render thread, except for the handles. */
	struct GrassTables
	{
		Draws::Versioned instances, owners, frame, visible, shapes, meshes;
		// The index buffer the draws bind, in units of kArenaUnitIndices. A new version needs no copy, since GrassIndicesCS writes all of it each
		// frame.
		Draws::Versioned indexArena;
		std::array<org::services::FilledVersion, 4> filled;        // instances, owners, shapes, meshes
		std::shared_ptr<org::Buffer> draw, draws, light, buckets;  // of a fixed size
		RenderGraph::BufferRef drawRef, lightRef, bucketsRef;
		org::OwnedDescriptorBinding wrapSampler;
		std::shared_ptr<const ComputeProgram> cull, args, copyIndices, lighting;
		// Stepped once per render (timeFrame), so a second depth commit in it sends the same pair.
		float timeBase = 0.0f, prevTimeBase = 0.0f;
		std::uint32_t timeFrame = ~0u;
		GrassShared::WindFrame wind;  // stepped with them
		bool windy = false;
		std::uint64_t relocationCursor = 0;  // GpuTextures::RelocatedViews
		std::vector<std::uint32_t> unbound;
		// As of the last commit that fit. An outgrown commit draws these.
		std::uint32_t sentInstanceSlots = 0, sentShapeSlots = 0, sentBucketSlots = 0, sentMeshSlots = 0;
		std::uint32_t missedCommits = 0;  // depth commits that left a hole
		// Since the last report.
		std::uint64_t uploads = 0, shapesSent = 0, bucketsSent = 0, unboundBuckets = 0, outgrown = 0;
	};

	// Posted with the revision's inputs, so the tables can grow to the mirror's slot counts.
	inline constexpr std::uint32_t kInstanceSlotsInput = 0, kShapeSlotsInput = 1, kMeshSlotsInput = 2, kArenaIndicesInput = 3, kInputWords = 4;
	inline constexpr std::uint32_t kArenaUnitIndices = 2;  // the arena is made of 32-bit words

	/** @brief Null without the scene's tables. */
	GrassTables* TablesOf(const Draws::SceneBuffers& a_scene);
	std::shared_ptr<GrassTables> SharedTablesOf(const Draws::SceneBuffers& a_scene);
	Api::SceneResourcesId TablesId();
	/** @brief The engine's frame times summed over the game updates, from the frame's globals. */
	float TakenFadeClock();
}
