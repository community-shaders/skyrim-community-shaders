#pragma once

// Interior Sun's window entry maps: one per sun cascade, in which Lighting and the volumetric light find the open windows.
// Drawcall Limit Fix's integration draws them.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstdint>
#include <string_view>

namespace DCLF::Integrations::InteriorSun::WindowEntries
{
	inline constexpr std::uint32_t kCascades = 3;
	inline constexpr std::array<std::string_view, kCascades> kEntryIds{ "InteriorSun::WindowEntriesNear", "InteriorSun::WindowEntriesFar",
		"InteriorSun::WindowEntriesDistant" };

	/** @brief Render thread, at CS's setup. Declares and publishes the maps and queues the programs. */
	void Setup();

	/** @brief Render thread. Whether the maps' ids are published. */
	bool Declared();
}
