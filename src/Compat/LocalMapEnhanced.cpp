#include "Compat/LocalMapEnhanced.h"

#include "Compat/Compat.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace Compat::LocalMapEnhanced
{
	namespace
	{
		constexpr const char* kSettings = "Data\\SKSE\\Plugins\\LocalMapEnhanced.ini";
		constexpr const char* kSection = "LocalMap";

		struct Filter
		{
			float saturation = 1.0f, warmth = 0.0f, paper = 0.0f;
		};
		// In the order of the file's Filter value: colour, natural, parchment.
		constexpr std::array<Filter, 3> kFilters{ { { 1.0f, 0.0f, 0.0f }, { 0.6f, 0.5f, 0.0f }, { 1.0f, 0.0f, 1.0f } } };

		// The mod's own defaults.
		LocalMapLook g_look{ .colour = true, .enhanced = true, .brightness = 1.15f, .outline = 0.25f };
	}

	void ReadSettings()
	{
		if (!IsLoaded(Mod::LocalMapEnhanced))
			return;
		// Not the Windows profile functions: a plugin that caches them would give the values from the game's start.
		CSimpleIniA ini;
		ini.SetUnicode();
		(void)ini.LoadFile(kSettings);
		const auto value = [&](const char* a_key, float a_default, float a_low, float a_high) {
			const auto read = static_cast<float>(ini.GetDoubleValue(kSection, a_key, a_default));
			return std::isfinite(read) ? std::clamp(read, a_low, a_high) : a_default;
		};
		// The filter counts only in a file without the values it stands for.
		Filter filter;
		if (!ini.GetValue(kSection, "ColorAmount") && !ini.GetValue(kSection, "Warmth") && !ini.GetValue(kSection, "PaperTone"))
			filter = kFilters[static_cast<std::size_t>(std::clamp(ini.GetLongValue(kSection, "Filter", 0), 0l, static_cast<long>(kFilters.size()) - 1))];
		g_look.saturation = value("ColorAmount", filter.saturation, 0.0f, 2.0f);
		g_look.warmth = value("Warmth", filter.warmth, -1.0f, 1.0f);
		g_look.paper = value("PaperTone", filter.paper, 0.0f, 1.0f);
		g_look.outline = value("Outline", 0.25f, 0.0f, 1.0f);
		g_look.brightness = value("Brightness", 1.15f, 0.5f, 2.0f);
	}

	const LocalMapLook& Read() { return g_look; }
}
