#pragma once

// A face whose actor's race has the IsBeastRace keyword scatters with the beast profile. DCLF takes it from a reference
// fact, captured with the node's record, and keeps it in the object's record, since it is per actor.

#include <cstdint>

namespace DCLF::Integrations::SubsurfaceScattering
{
	inline constexpr std::uint32_t kObjectBeastRace = 1u << 3;
	inline constexpr std::uint32_t kRecordBeastRace = 1u << 0;

	// The engine never fits the shape's bound to its pose (NiAVObject::Flag::kFixedBound).
	inline constexpr std::uint32_t kFeatureFixedBound = 1u << 8;
}
