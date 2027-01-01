#pragma once

// Self-contained so features can include it.

#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Render/Payload/Latched.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Utils/Zones.h"

#include "RenderGraph/ComputeProgram.h"
#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace SceneRenderer::Draws
{
	struct ZBucketPlan;
	struct PlainBucketPlan;
	/**
	 * @brief A deferred range's plain draw bucket. Its draws are at [first, first + capacity) of the main sequences, and the count at
	 * countWord of plainCounts. `alternate` serves the frames that draw the range's alternate programs.
	 */
	struct DeferredCall
	{
		std::uint32_t set = 0, first = 0, capacity = 0, countWord = 0;
		std::uint8_t stencilRef = 0;
		rhi::PipelineHandle pipeline{}, alternate{};
		bool operator==(const DeferredCall&) const = default;
	};

	/**
	 * @brief What one segment's passes record against. Per-frame values live in the latch. Replaced only when it changes, so its identity is
	 * what a recording is prepared for.
	 */
	struct PassFrame
	{
		std::array<std::uint32_t, kTerrainGroups> terrainCapacity{};
		// MainLayout's, drawn by the CPU pipeline.
		std::uint32_t forwardCapacity = 0;
		std::uint32_t refractionCapacity = 0;
		std::uint32_t sequenceDraws = 0, sequenceDecals = 0;
		std::uint32_t width = 0, height = 0;     // the main pass viewport
		float minDepth = 0.0f, maxDepth = 1.0f;  // the engine uses [0, 0.999998]
		rhi::DescriptorHeapHandle resourceHeap{};
		rhi::DescriptorHeapHandle samplerHeap{};
		IndirectState indirect{};
		// The revision's pipelines, null when a family is not drawn. Recording reads only these, whatever has been published since.
		std::array<std::shared_ptr<const FamilyPipelines>, Extensions::kDrawFamilies> families{};
		// A grown layout gets a new block, so a frame in flight keeps reading its own.
		std::shared_ptr<const org::LatchBlock> latch;
		// One Z-prepass call per bucket. Phase 2's ranges are the same, offset by sequenceDraws.
		struct ZCall
		{
			std::uint32_t bucket = 0, first = 0, capacity = 0;
			rhi::PipelineHandle pipeline{};
			// A terrain group 1 bucket's near twin, drawn into main depth with Terrain Blending's offset, then into its terrain depth without.
			bool terrainNear = false;
			// Writes IDs beside the depth, for the foliage visibility path.
			rhi::PipelineHandle foliageIds{};
			bool operator==(const ZCall&) const = default;
		};
		LatchedList latched;
		MainLatchLayout latchLayout;
		// The bucket draws and BuildDraws' bucket tables. The tables are part of the shape, because a pipeline that starts to draw can change
		// them alone and the latch's copies are written once per shape. A draw whose pipeline has no bucket is dropped.
		std::shared_ptr<const ZBucketPlan> zPlan;          // empty in the colour segment
		std::shared_ptr<const PlainBucketPlan> plainPlan;  // null in the depth segment

		/** @brief A member added above must be added here (ShapeFields.h). */
		auto Fields() const
		{
			using enum FieldUse;
			const auto& [terrainCapacity_, forwardCapacity_, refractionCapacity_, sequenceDraws_, sequenceDecals_, width_, height_, minDepth_,
				maxDepth_, resourceHeap_, samplerHeap_, indirect_, families_, latch_, latched_, latchLayout_, zPlan_, plainPlan_] = *this;
			return std::make_tuple(FieldOf("latch", latch_), FieldOf("sequenceDraws", sequenceDraws_), FieldOf("sequenceDecals", sequenceDecals_),
				FieldOf("terrainCapacity", terrainCapacity_), FieldOf("forwardCapacity", forwardCapacity_), FieldOf("refractionCapacity", refractionCapacity_),
				FieldOf("width", width_), FieldOf("height", height_), FieldOf("minDepth", minDepth_), FieldOf("maxDepth", maxDepth_),
				FieldOf("resourceHeap", resourceHeap_), FieldOf("samplerHeap", samplerHeap_),
				FieldOf("latched", latched_), FieldOf("indirect", indirect_), FieldOf<Contents>("families", families_),
				FieldOf<Contents>("zPlan", zPlan_), FieldOf<Contents>("plainPlan", plainPlan_), FieldOf<Implied>("latchLayout", latchLayout_));
		}
		/** @brief Whether a recording and latch tables made for o serve this frame. */
		bool SameShape(const PassFrame& o) const;
	};

	// Registered frame data (Api::FrameData) that the draws read at t16 and up, latched every epoch.
	struct FrameBuffer
	{
		std::uint32_t textureRegister = 0;
		std::uint32_t stride = 0;
		std::uint32_t elements = 0;
		std::span<const std::byte> (*contents)() = nullptr;
		std::shared_ptr<org::Buffer> copy;

		bool SameShape(const FrameBuffer& a_other) const
		{
			return textureRegister == a_other.textureRegister && stride == a_other.stride && elements == a_other.elements;
		}
	};

	/** @brief Per kept table, the content epoch a build trims its journal to. */
	struct TablesContentEpochs
	{
		std::uint64_t objects = 0, extras = 0, geometries = 0;
		bool operator==(const TablesContentEpochs&) const = default;
	};

	/** @brief DecalSortCS.hlsl's push constants. The sort reads a bucket's staging half and writes the half its plain draw reads. */
	struct DecalSortConstants
	{
		std::uint32_t sequencesIndex;  // the main sequences
		std::uint32_t countIndex;
		std::uint32_t stagingBase;
		std::uint32_t capacity;        // slots per half
		std::uint32_t sequenceStride;  // bytes
		std::uint32_t countOffset;     // the count word's byte offset
	};
	constexpr std::uint32_t kDecalSortConstantWords = sizeof(DecalSortConstants) / 4;
	constexpr std::uint32_t kDecalSortGroup = 64;  // must match DecalSortCS.hlsl

	struct IndexPool;
}
