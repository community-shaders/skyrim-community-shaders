#pragma once

// Interior Sun: the sun through mapped interior windows (InteriorSunWindows.json) and through holes in the room's shell (Openings.h). A window pane is a Lighting object whose diffuse
// texture has a rule, and whose mesh passes the rule's mesh lists. Its property record carries the rule's code, a reference fact
// carries the mesh's class, and the join sets two feature object bits: any pane, and a pane left out of the sun's casters while
// window shadows draw (a pane without transmitOnly lets the sun through its open parts instead).

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Integrations::InteriorSun
{
	// Its contributor bits in the Lighting property record: the rule code (InteriorSunWindows::RuleCode).
	inline constexpr std::uint32_t kPaneRuleShift = 3;
	inline constexpr std::uint16_t kPaneRule = 0x1Fu << kPaneRuleShift;

	// Its feature object bits: the object is a window pane; the pane is left out of the sun's casters while window shadows draw.
	inline constexpr std::uint32_t kFeaturePane = 1u << 0;
	inline constexpr std::uint32_t kFeaturePaneCaster = 1u << 1;
	// The object is a window whose emissive colour the Window Glow Multiplier scales.
	inline constexpr std::uint32_t kFeaturePaneGlow = 1u << 4;
	// The object is part of the room's static shell, which the opening detection searches for holes.
	inline constexpr std::uint32_t kFeatureShell = 1u << 6;

	Api::Feature Integration();
}
