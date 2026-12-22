#pragma once

// Community Shaders' part of the diagnostic capture (Diagnostics/Capture/Capture.h): the capture's host, and the sections that need no scene
// renderer: frames.csv and the GPU timings, memory, settings, the load order, the logs, the screenshot and the traces of code outside it.
// The scene renderer registers its own sections, and fills in its part of the shared files through the functions below.

#include <cstdint>
#include <functional>
#include <optional>

#include <nlohmann/json.hpp>

namespace Diagnostics::Sections
{
	/** @brief SKSE's PostPostLoad, before the features': sets the capture's host and registers the sections. */
	void Install();

	/** @brief Counts the Present and advances the capture. Render thread, every Present. */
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

	/** @brief Install only. a_fill adds to features.json at the window's end. Render thread. */
	void AddToFeatures(std::function<void(nlohmann::json&)> a_fill);
}
