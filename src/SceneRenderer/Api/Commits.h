#pragma once

#include <cstdint>
#include <string_view>

namespace SceneRenderer::Api
{
	class CommitContext;

	enum class CommitKind : std::uint8_t
	{
		Depth,   // main depth epoch, whose graph also runs the next frame's state passes
		Colour,  // main colour epoch
		Shadow,  // the shadow epoch's shared inputs
	};

	/**
	 * @brief Writes a feature's part of a commit's frame data. Render thread, after the vertex stream uploads and before any pass runs.
	 * The name is a string literal.
	 */
	struct CommitHook
	{
		std::string_view name;
		void (*commit)(const CommitContext& a_commit) = nullptr;
	};

	/**
	 * @brief A float4 in Core's feature rows of PS b13, from c17 up to Extensions::kFrameConstantRowsEnd. One of the two callbacks fills it:
	 *
	 * - sample: render thread, in each main commit.
	 * - capture: game side, with the frame's globals. For values of the engine. a_out is zeroed.
	 */
	struct FrameConstantRow
	{
		std::string_view name;
		std::uint32_t row = ~0u;
		void (*sample)(float* a_out) = nullptr;
		void (*capture)(float* a_out) = nullptr;
	};
}
