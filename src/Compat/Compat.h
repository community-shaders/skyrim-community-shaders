#pragma once

#include <cstdint>
#include <string_view>

// Other SKSE mods that Community Shaders works around, each in its own file in this folder (docs/development/mod-compatibility.md).

namespace Compat
{
	enum class Mod : std::uint8_t
	{
		Precision,
		ImmersiveEquipmentDisplays,
		SimpleDualSheath,
		ImprovedCamera,
		Cbpc,
		HdtSmp,
		Evlas,
		WindsweptTreeLod,
		DisplayTweaks,
		SplashesOfStorms,
		MoonAndStars,
		FlatMapMarkers,
		LocalMapUpgrade,
		LocalMapEnhanced,
		Count
	};

	/** @brief Main thread, at SKSE's kPostLoad, when every plugin is loaded. Logs the loaded ones. */
	void Detect();

	/** @brief Any thread. False before Detect. */
	bool IsLoaded(Mod a_mod);

	std::wstring_view Dll(Mod a_mod);
}
