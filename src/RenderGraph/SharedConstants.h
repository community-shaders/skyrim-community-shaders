#pragma once

#include "RenderGraph/Frame/SegmentId.h"
#include "RenderGraph/ShaderBindings.h"

#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <memory>

namespace org
{
	class RecordingContext;
	class RenderGraph;
	class RenderPass;
}

/**
 * @brief CS's shared constant buffers for graph passes: the engine's FrameBuffer (PerFrame, b12) and CS's SharedData (b5) and
 * FeatureData (b6), in cbuffer packing. Each step of a stage writes the values into its own latch at its hook, and the stage's
 * first pass copies them into that step's buffers, so a kept recording reads this frame's values. A client opts in with
 * ClientDesc::sharedConstants. Render thread, except Declare and Index.
 */
namespace SharedConstants
{
	/** @brief In a SHARED entry's order. */
	struct Handles
	{
		ShaderBindings::Handle frameBuffer = 0, sharedData = 0, featureData = 0;
	};
	/** @brief Push words of a SHARED entry. */
	inline constexpr std::uint32_t kWords = ShaderBindings::Words<Handles>();

	struct Bindings
	{
		org::DeclaredViewToken frameBuffer, sharedData, featureData;
	};

	/** @brief Graph build, once Ready, in a pass whose host tag is its step's (TagOf). */
	Bindings Declare(org::PassBuilder& a_builder);

	Handles Index(const org::RecordingContext& a_recording, const Bindings& a_bindings);

	/** @brief Setup, once CS sized FeatureData (State::SetupResources). Fatal when the buffers or latch blocks cannot be made. */
	void Make();

	bool Ready();

	/** @brief The host tag of the passes of a segment's step, which names the buffers Declare declares. */
	std::uint64_t TagOf(RenderGraph::Frame::SegmentId a_segment, std::uint32_t a_point);

	/** @brief A segment's upload pass, for the upload points in a_points (a bit each). */
	std::shared_ptr<org::RenderPass> MakeUploadPass(RenderGraph::Frame::SegmentId a_segment, std::uint64_t a_points);

	/** @brief Writes the values D3D11 would read now. The frame camera stands in for the engine's FrameBuffer in a segment that draws from
	*  the main camera. Inside an epoch or a held run. */
	void Commit(RenderGraph::Frame::SegmentId a_segment, std::uint32_t a_point);
}
