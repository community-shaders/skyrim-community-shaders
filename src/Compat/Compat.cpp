#include "Compat.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <string>

namespace Compat
{
	namespace
	{
		struct Known
		{
			std::string_view name;
			std::wstring_view dll;
		};

		// One row per Mod, in its order.
		constexpr std::array<Known, static_cast<std::size_t>(Mod::Count)> kKnown{ {
			{ "Precision", L"Precision.dll" },
			{ "Immersive Equipment Displays", L"ImmersiveEquipmentDisplays.dll" },
			{ "Simple Dual Sheath", L"SimpleDualSheath.dll" },
			{ "Improved Camera SE", L"ImprovedCameraSE.dll" },
			{ "CBPC", L"cbp.dll" },
			{ "HDT-SMP", L"hdtSMP64.dll" },
			{ "EVLaS", L"EVLaS.dll" },
			{ "Windswept Tree LOD", L"K747_LodWind.dll" },
			{ "SSE Display Tweaks", L"SSEDisplayTweaks.dll" },
			{ "Splashes of Storms", L"po3_SplashesOfStorms.dll" },
			{ "Moon and Stars", L"po3_MoonMod.dll" },
			{ "Flat Map Markers", L"FlatMapMarkersSSE.dll" },
			{ "Local Map Upgrade", L"LocalMapUpgrade.dll" },
			{ "Local Map Enhanced", L"LocalMapEnhanced.dll" },
		} };
		static_assert(std::ranges::none_of(kKnown, [](const Known& a_known) { return a_known.dll.empty(); }), "a Mod has no row in kKnown");

		std::array<std::atomic<bool>, static_cast<std::size_t>(Mod::Count)> g_loaded{};
	}

	void Detect()
	{
		std::string found;
		for (std::size_t i = 0; i < kKnown.size(); ++i) {
			const auto& mod = kKnown[i];
			if (!::GetModuleHandleW(mod.dll.data()))
				continue;
			g_loaded[i].store(true, std::memory_order_release);
			found += fmt::format("{}{}", found.empty() ? "" : ", ", mod.name);
		}
		logger::info("[Compat] loaded mods that CS works around: {}", found.empty() ? "none" : found);
	}

	bool IsLoaded(Mod a_mod) { return g_loaded[static_cast<std::size_t>(a_mod)].load(std::memory_order_acquire); }

	std::wstring_view Dll(Mod a_mod) { return kKnown[static_cast<std::size_t>(a_mod)].dll; }
}
