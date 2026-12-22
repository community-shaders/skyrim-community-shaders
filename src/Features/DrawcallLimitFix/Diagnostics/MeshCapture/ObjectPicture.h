#pragma once

// The capture's object picture: which draw, and which of its triangles, the Z-prepass left at each pixel. The depth epoch draws its
// sequences once more, each by itself, over the finished depth. The capture's copies of what the anchor frame's passes write
// (Diagnostics/Sections/Anchor.h) bring it to the host. Covers the GPU-driven Z-prepass's bucket draws.

#include "SceneRenderer/Scene/Model/Records.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <OpenRenderGraph/Capture.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace SceneRenderer::Api
{
	class PassContext;
	class PassOut;
}

namespace DCLF::Diagnostics::ObjectPicture
{
	/** @brief Any thread. Whether the depth epoch should be built with the picture's passes. Part of the graph conditions. */
	bool Wanted();

	/** @brief diag.object-picture: the picture's passes, in a graph built for it. */
	void Emit(const Api::PassContext& a_context, Api::PassOut& a_out);

	/** @brief Render thread. Starts the picture's pipelines on a worker. False, with the reason, when there is nothing to picture. */
	bool Begin(std::string& a_why);

	enum class State : std::uint8_t
	{
		Idle,
		Building,  // its pipelines, then the graph with its passes
		Ready,     // every frame takes one
		Failed     // Why() says
	};
	/** @brief Render thread, once a frame after Begin. */
	State Poll();
	const std::string& Why();

	/** @brief What the capture copies of its passes. The render graph's host thread. */
	std::optional<org::capture::CopyChoice> Choose(const org::capture::WriteInfo& a_info);
	bool WantsInputs(std::string_view a_pass);

	/** @brief What reading a frame's picture needs besides the copies. */
	struct Shot
	{
		std::uint32_t width = 0, height = 0;
		std::uint32_t slots = 0, phaseTwoBase = 0;
		bool tooSmall = false;
		std::uint32_t pipelines = 0, pipelinesFailed = 0, pipelinesMissing = 0;
		std::uint64_t stageBytes = 0;
		double pipelineMs = 0.0;
	};
	/** @brief Render thread, at the Present that ends the frame, before End. */
	Shot Take();

	struct Draw
	{
		std::uint32_t slot = 0;  // the sequence's, and the pixels' draw number
		bool phaseTwo = false;
		DrawSequence sequence{};
		std::uint32_t pixels = 0;
	};
	struct Picture : Shot
	{
		std::vector<std::uint32_t> draw;      // per pixel the draw's slot, kNone without one
		std::vector<std::uint32_t> triangle;  // within the draw
		std::vector<std::uint32_t> depth;     // the depth's bits
		std::vector<Draw> draws;              // every draw the GPU made, by slot
	};
	inline constexpr std::uint32_t kNone = ~0u;
	/** @brief Any thread. False, with the reason, when the copies do not have it. */
	bool Read(const Shot& a_shot, const org::capture::ContentsRecord& a_contents, Picture& a_picture, std::string& a_why);

	/** @brief Render thread. Ends the request. The next graph has no picture. */
	void End();
}
