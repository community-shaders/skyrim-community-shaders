#pragma once

#include <cstdint>
#include <string>
#include <string_view>

/**
 * @brief The D3D12 builds' second source rewrite. D3D12's layouts hold root constants and tables of the pass's views, so every register
  * declaration except the push blocks becomes a table's register or a read through Common/DCLFFrameRecord.hlsli. Vulkan maps them in its layouts.
 */
namespace SceneRenderer::FrameSource
{
	// The bound pass-wide blocks (kFramePushVS, then kFramePushPS): block ordinal n is register(bn, space9).
	inline constexpr std::uint32_t kBoundBlockSpace = 9;
	// For a second block at one register: the layout binds the same table at each space.
	inline constexpr std::uint32_t kBoundBlockSpaces = 2;
	// Bound frame texture n is register(tn, space11).
	inline constexpr std::uint32_t kBoundTextureSpace = kBoundBlockSpace + kBoundBlockSpaces;
	// DCLFObjects.hlsli, DCLF_BOUND_ROWS: register(b0, space12) the pipeline row, b1 the material row.
	inline constexpr std::uint32_t kBoundRowSpace = kBoundTextureSpace + 1;
	inline constexpr std::uint32_t kBoundRows = 2;

	struct Options
	{
		bool pixel = false;
		// Blocks come from the view's push words and textures by heap index from the frame record.
		bool shadow = false;
	};

	struct Result
	{
		std::string source;  // empty with an error
		std::string error;
	};

	Result Rewrite(std::string_view a_preprocessed, const Options& a_options);
}
