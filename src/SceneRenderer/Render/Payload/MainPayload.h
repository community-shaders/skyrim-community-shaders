#pragma once

// DCLF's pool writes the main payload and the render thread's commit reads it.

#include "SceneRenderer/Extensions/PayloadProducts.h"
#include "SceneRenderer/Render/Main/FrameLayout.h"
#include "SceneRenderer/Render/Payload/KeptStores.h"
#include "SceneRenderer/Render/Payload/MainRows.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "Snapshot/Holders.h"

#include <span>

namespace SceneRenderer::Draws
{
	/** @brief A material row is journalled in four parts, since engine controllers move an animated material every frame. */
	inline constexpr std::size_t kMaterialRowParts = 4;
	static_assert(kMaterialRowBytes % kMaterialRowParts == 0 && kMaterialRowVS % (kMaterialRowBytes / kMaterialRowParts) == 0 &&
				  kMaterialRowPS % (kMaterialRowBytes / kMaterialRowParts) == 0 && kMaterialRowHeader % (kMaterialRowBytes / kMaterialRowParts) == 0);

	struct MainInputs
	{
		ResourceAddresses addresses{};
		std::uint32_t tablesGeneration = 0;
		// The oldest content epoch any backing holds, which the journals keep changes back to. ~0 means none.
		std::uint64_t inputsOldestContentEpoch = 0;
		std::uint64_t materialRowsOldestContentEpoch = 0, pipelineRowsOldestContentEpoch = 0;
	};

	/** @brief What one main build makes, for both segments. Immutable once the build hands it over. */
	struct MainPayload
	{
		MainInputs inputs;
		GeometryDrawsOut geometryDraws;
		// Into the publication's tables, which the draws holding this payload keep alive.
		std::span<const Api::VertexStreamRow> streamRows;
		KeptView<MaterialRow> materialRows;
		KeptView<PipelineRow> pipelineRows;
		KeptView<DrawInput> resident;  // the resident region's inputs
		Extensions::PayloadProducts products;
		std::shared_ptr<const StreamViews> streams;
		// What this build did with each object, for set parity.
		std::vector<std::uint8_t> objectState;
		std::array<std::uint32_t, kDecalGroups> decalCount{};
		// The frame textures the frame's colour pipelines read, which only the commit can resolve.
		std::array<std::uint64_t, 2> frameRegisters{};
		// Merged into IndirectDraws::Stats by the commit.
		std::uint32_t decalsDrawn = 0;
		std::uint32_t residentDraws = 0, residentUndrawable = 0;
		std::uint32_t residentResyncs = 0;
		std::uint32_t residentResyncReasons = 0;  // bit k: kResyncReasons' k
		std::uint32_t residentDecalRetakes = 0;   // builds whose decal groups' counts moved
	};
}
