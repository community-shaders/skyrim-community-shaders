// The diagnostic capture's scene-lane sections, run at a pass's end only when a capture asks.

#include "Internal.h"

#include <algorithm>
#include <string>

namespace SceneRenderer::Scene
{

	std::string Coordinator::LeftOutText() const
	{
		const auto name = [](Ineligible a_reason) { return kIneligibleNames[static_cast<std::size_t>(a_reason)]; };
		std::string text = "shape\tname\tnever classified\tnot a candidate\tnot drawn in its last pass\n";
		for (const auto& [geometry, entry] : tracked) {
			if (entry.slot != kNoObjectSlot && entry.candidateReason == Ineligible::None && entry.accumulateReason == Ineligible::None)
				continue;
			std::string shape = geometry->name.c_str() ? geometry->name.c_str() : "";
			std::ranges::replace(shape, '\t', ' ');
			text += fmt::format("{:#x}\t{}\t{}\t{}\t{}\n", reinterpret_cast<std::uintptr_t>(geometry), shape, entry.candidateFrame ? 0 : 1, name(entry.candidateReason),
				name(entry.accumulateReason));
		}
		return text;
	}
}
