#pragma once

// Community Shaders' part of the diagnostic capture: its host, and the sections that need no scene renderer. The scene renderer registers
// its own and adds to the shared files through the functions below.

#include <cstdint>
#include <functional>
#include <optional>

#include <nlohmann/json.hpp>

namespace Diagnostics::Sections
{
	/** @brief SKSE's PostPostLoad, before the features'. */
	void Install();

	/** @brief Render thread. */
	void OnPresent();

	/** @brief The scene renderer, as the shared sections need it. Render thread. */
	struct Scene
	{
		std::function<std::optional<std::uint32_t>()> step;  // its scene frame. None when it is not installed.
		std::function<bool()> draws;                         // whether it submits the main opaque epoch
	};

	/** @brief Install only. */
	void SetScene(Scene a_scene);

	/** @brief Install only. a_fill adds to environment.json at the window's end. Render thread. */
	void AddToEnvironment(std::function<void(nlohmann::json&)> a_fill);
}
