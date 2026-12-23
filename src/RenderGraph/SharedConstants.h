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
 * @brief CS's shared constant buffers for graph passes, with the bytes D3D11 passes see at the same point of the frame.
 *
 * Covers the engine's FrameBuffer (PerFrame, b12) and CS's SharedData (b5), FeatureData (b6) and Permutation (b4).
 * Each step of a stage writes the values into a latch of its own at its hook, and the stage's first pass copies every step's
 * values into buffers of that step's. So a recording kept across frames still reads this frame's values, and no step waits for
 * the readers of the one before. Unlike a LATCH entry these keep cbuffer packing.
 * A frame anchor client opts in with ClientDesc::sharedConstants. Render thread, except Declare and Index.
 */
namespace SharedConstants
{
	/** @brief The four handles of a SHARED entry, in its order. */
	struct Handles
	{
		ShaderBindings::Handle frameBuffer = 0, sharedData = 0, featureData = 0, permutation = 0;
	};

	struct Bindings
	{
		org::DeclaredViewToken frameBuffer, sharedData, featureData, permutation;
	};

	/** @brief Graph build, in a pass whose host tag is its step's (TagOf). Call only with Ready() true. */
	Bindings Declare(org::PassBuilder& a_builder);

	/** @brief Record time. */
	Handles Index(const org::RecordingContext& a_recording, const Bindings& a_bindings);

	/**
	* @brief Setup, once (Engine::Setup), after the runtime started and CS sized FeatureData (State::SetupResources). Makes the
	* buffers and the latch blocks. Fatal when they cannot be made: graph passes read them, and graph mode has no path without them.
	*/
	void Make();

	bool Ready();

	/** @brief One upload point per step of a declared segment, each with its own latch block. A step past the last would read another's values. */
	inline constexpr std::uint32_t kUploadPoints = 38;

	/** @brief The host tag of the passes of a segment's step (RenderGraphPass::SetHostTag): it names the buffers Declare declares. */
	std::uint64_t TagOf(RenderGraph::Frame::SegmentId a_segment, std::uint32_t a_point);

	/** @brief A segment's upload pass: copies the latch region of each upload point in a_points (a bit each) into that point's buffers. */
	std::shared_ptr<org::RenderPass> MakeUploadPass(RenderGraph::Frame::SegmentId a_segment, std::uint64_t a_points);

	/**
	* @brief Writes the values D3D11 would read now into upload point a_point. Native's frame camera stands in for the engine's
	* FrameBuffer in a segment that draws from the main camera. Inside an epoch or a held run.
	*/
	void Commit(RenderGraph::Frame::SegmentId a_segment, std::uint32_t a_point);


	/** @brief Debug check with CS_ORG_SHARED_CONSTANTS_CHECK=1. Reads the D3D11 buffers back and compares, stalling on the readback. */
	void CheckAfterRun();
}

