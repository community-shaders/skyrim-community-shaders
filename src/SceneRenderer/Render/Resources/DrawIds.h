#pragma once

// The main view's IDs, which the Z-prepass writes for grass and foliage. Features include this header directly, so it must stay
// self-contained.

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/GraphResources.h"
#include "SceneRenderer/Render/Payload/Versioned.h"

#include <Render/PassBuilders.h>

#include <cstdint>
#include <memory>

namespace SceneRenderer::Draws
{
	class FoliageDemand;

	/** @brief The foliage visibility path's buffers (FoliageLayout.h). The declared ones are one element each while the ID target is absent. */
	struct FoliageBuffers
	{
		::RenderGraph::Frame::DeclaredBuffer records;  // a draw's rows and the place of its posed vertices, by its number
		::RenderGraph::Frame::DeclaredBuffer tables;
		::RenderGraph::Frame::DeclaredBuffer pixels;  // the screen's foliage pixels, list by list
		Versioned posed;                              // the posed vertices, in pose groups
		std::shared_ptr<FoliageDemand> demand;        // how many groups `posed` must hold
		Versioned numbers;                            // each object's first number
	};

	/** @brief Render thread, at setup. Exteriors only. */
	::RenderGraph::Frame::DeclaredTexture2D DeclareDrawIds();

	/** @brief Render thread, at setup. Null in a session without the path. */
	std::shared_ptr<const FoliageBuffers> MakeFoliageBuffers(std::uint32_t a_objects);

	/** @brief Whether this frame has the path's buffers. Every pass of the path asks this, so that they agree (HasIdTarget). */
	bool HasFoliageBuffers(const org::PassPrepareContext& a_preparation, const org::DeclaredViewToken& a_records);
}
