#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <rhi.h>
#include <string>
#include <type_traits>
#include <vector>

struct ID3D11RasterizerState;

namespace SceneRenderer
{
	using RasterStateArray = ID3D11RasterizerState* [2][3][12][2];  // [fill][cull][depth bias][scissor]

	RasterStateArray& EngineRasterStates();

	/** @brief The engine's state objects in RHI terms. They never change after the engine made them. */
	struct EngineStateTable
	{
		struct Blend
		{
			rhi::BlendState state{};
			std::string error;              // empty when the RHI can express it
			bool readsBlendFactor = false;  // the RHI state lacks the factor
		};
		struct DepthBias
		{
			float bias = 0.0f, clamp = 0.0f, slope = 0.0f;
			bool known = false;
		};
		struct DepthStencil
		{
			rhi::DepthStencilState state{};
			bool known = false;
		};
		static constexpr std::uint32_t kBlendModes = 7, kWriteModes = 13, kDepthModes = 6, kStencilModes = 40;

		std::array<DepthBias, std::extent_v<RasterStateArray, 2>> depthBias;  // by mode. The same across the engine's cull modes
		std::optional<bool> frontCCW;                                         // every state and CS cascade copy has the same
		// The engine's own blend states, and the variants that replace them in the G-buffer pass.
		std::vector<Blend> forward, deferred;
		std::vector<DepthStencil> depthStencil;

		/** @brief Null when out of range. */
		static const Blend* BlendAt(const std::vector<Blend>& a_table, std::uint32_t a_blendMode, std::uint32_t a_alphaToCoverage, std::uint32_t a_writeMode, std::uint32_t a_extra);
		const DepthStencil* DepthStencilAt(std::uint32_t a_depthMode, std::uint32_t a_stencilMode) const;
	};
	/** @brief The main thread once the game data has loaded, or the render thread. */
	std::shared_ptr<const EngineStateTable> ReadEngineStateTable();

	/**
	 * @brief The depth-bias mode of the engine's decal groups (AE 106586, AE 106587). Opaque decals use 6 + disableSunShadows while
	 * ToggleDepthBias is set, and blended ones always 10 + disableSunShadows.
	 */
	std::uint32_t DecalDepthBiasMode(std::uint32_t a_decalGroup);
	/** @brief For another accumulator, with its +0x51 (disableSunShadows, or a menu's closest point sort). */
	std::uint32_t DecalDepthBiasMode(std::uint32_t a_decalGroup, bool a_variant);
}
