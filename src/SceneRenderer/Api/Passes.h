#pragma once

#include "RenderGraph/BufferRef.h"
#include <cstdint>
#include <memory>
#include <string_view>

namespace org
{
	class RenderPass;
}

namespace SceneRenderer::Api
{
	class PassContext;
	class PassOut;
	class PassSetup;

	enum class PassKind : std::uint8_t
	{
		Compute,
		Copy,
		Render,
	};

	/** @brief Default is the graphics queue for copy and compute, and no preference for render. */
	enum class PassQueue : std::uint8_t
	{
		Default,
		Compute,
		None,
	};

	struct FrameRows
	{
		std::uint64_t address = 0;
		RenderGraph::BufferRef ref;
		std::uint32_t count = 0;
	};

	/**
	 * @brief A graph pass the schedule (Schedule/Frame.cpp) names by key, made at graph build. Set exactly one of make, which returns one
	 * pass or null, and emit, which adds any number. "{view}" in passName becomes the view's prefix.
	 *
	 * - setup: render thread, once, when the scene's GPU tables are made. The pass is skipped while its result is null.
	 *   Only valid in a Main or View epoch.
	 * - frameRows: lets a recording the graph keeps across frames find this frame's backing. One pass at most, scheduled in main.depth
	 *   before core.z.build-draws.
	 * - cpuPipeline: also record the pass in the CPU-driven pipeline, on the graphics queue. False leaves the work to the CPU there.
	 * - recordAtExecution: CPU-driven pipeline only, recorded late when the commit opens its site. gpuLate does the same in the GPU-driven
	 *   graph, recorded by its epoch.
	 * - present: asked at graph build. A pass that is not present is left out.
	 */
	struct PassDef
	{
		std::string_view key;
		std::string_view passName;
		PassKind kind = PassKind::Compute;
		PassQueue queue = PassQueue::Default;
		std::shared_ptr<org::RenderPass> (*make)(const PassContext& a_context) = nullptr;
		void (*emit)(const PassContext& a_context, PassOut& a_out) = nullptr;
		std::shared_ptr<const void> (*setup)(const PassSetup& a_setup) = nullptr;
		FrameRows (*frameRows)() = nullptr;
		bool cpuPipeline = false;
		bool recordAtExecution = false;
		bool gpuLate = false;
		bool (*present)() = nullptr;
	};
}
