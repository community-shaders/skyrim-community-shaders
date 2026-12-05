#pragma once

// Helpers and session state that PhysicalSky.cpp and its settings UI files share.
// The UI lives in separate files to keep the feature file readable.
// The functions are defined in PhysicalSky.cpp.

#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Features/PhysicalSky.h"

#include <string>

namespace PhysicalSkyDetail
{
	/** @brief Editor ID of the worldspace the player is in, or empty when there is none. Live engine read. */
	std::string GetCurrentWorldspaceEditorID();

	/** @brief Zeroes negative or non-finite channels of a light color, since light cannot be negative. */
	void ClampLightColor(float3& color);

	/** @brief Luminance of a linear sRGB color in the active working gamut, matching Color::RGBToLuminance. */
	float GetWorkingLuminance(const float3& color);

	/// Session UI state of the scene picker: the mixture a scene page is about to write, and the
	/// context it was seeded for. Not persisted, and deliberately outside `settings`.
	struct SceneAerosolPicker
	{
		Aerosol::Type type = Aerosol::Type::Custom;
		float loading = 1.f;
		float humidity = 50.f;
		SceneSettingsManager::SceneContextId context;
		bool seeded = false;
	};

	inline SceneAerosolPicker sceneAerosolPicker;
}
