#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

/**
 * @brief The pulled builds' source rewrite. Standard library only.
 */
namespace SceneRenderer::PulledSource
{
	// The rows' textures: the engine's t0 to t15, and the features' from t80 on (DCLFObjects.hlsli, DCLFMaterialTextureIndex).
	inline constexpr std::uint32_t kEngineTextures = 16;
	inline constexpr std::uint32_t kFirstFeatureTexture = 80, kFeatureTextures = 18;

	struct Options
	{
		// By texture register: read at the material row's index.
		std::array<bool, 128> materialTexture{};
		std::uint32_t shadowMaskSlot = 14;  // read at the pipeline row's index, as its sampler is
		std::uint32_t samplerSlots = 16;    // s0 to s(n-1) are read from the rows
		// Members kept as statics. The others are loaded where they are read.
		const std::unordered_set<std::string>* eager = nullptr;
	};

	struct Result
	{
		std::string source;  // empty with an error
		std::string error;
		std::uint32_t textures = 0, samplers = 0, members = 0, lazy = 0;
	};

	/** @brief Block members that can't become macros, because some shader names them as a field or assigns them. */
	std::unordered_set<std::string> EagerRowNames(const std::vector<std::filesystem::path>& a_files);

	/** @brief Fails on a line that declares a register of the rows in a form it doesn't know. */
	Result Rewrite(std::string_view a_source, const Options& a_options);
}
