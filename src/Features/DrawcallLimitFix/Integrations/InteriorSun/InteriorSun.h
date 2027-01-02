#pragma once

// The sun through mapped interior windows (InteriorSunWindows.json) and through holes in the room's shell (Openings.h). A window pane is
// a Lighting object whose diffuse texture has a rule and whose mesh passes the rule's mesh lists.

#include <cstdint>

namespace DCLF::Integrations::InteriorSun
{
	// Contributor bits in the Lighting property record: InteriorSunWindows::RuleCode.
	inline constexpr std::uint32_t kPaneRuleShift = 3;
	inline constexpr std::uint16_t kPaneRule = 0x1Fu << kPaneRuleShift;

	// Feature object bits.
	inline constexpr std::uint32_t kFeaturePane = 1u << 0;
	inline constexpr std::uint32_t kFeaturePaneCaster = 1u << 1;  // left out of the sun's casters while window shadows draw
	inline constexpr std::uint32_t kFeaturePaneGlow = 1u << 4;    // the Window Glow Multiplier scales its emissive colour
	inline constexpr std::uint32_t kFeatureShell = 1u << 6;       // part of the static shell that the opening detection searches for holes
}
