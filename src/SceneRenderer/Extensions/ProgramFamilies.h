#pragma once

#include "SceneRenderer/Api/DrawFamilies.h"
#include "SceneRenderer/Gpu/Pipelines/ProgramFamilySlots.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace SceneRenderer::Extensions
{
	inline constexpr std::size_t kProgramFamilies = static_cast<std::size_t>(Api::ProgramFamily::Count);

	// What Core reads of a key's family per object per frame, as data. The extra entry at kProgramFamilies describes a plain Lighting
	// key.
	struct ProgramFamilyRules
	{
		std::uint32_t keyBit = 0;  // 0 for a Lighting key
		std::uint32_t spareShift = 0;
		std::uint8_t kind = 0;        // material kind of its keys' shader
		bool depthSegment = true;     // false for ForwardOrDecal and DeferredRanges: no depth segment input or Z-prepass bucket
		bool deferredRanges = false;  // drawn only by the deferred ranges, view bit kViewWater
		bool rootViewsForwardOnly = false;
		std::uint32_t projectedPassBit = 0;      // 0 means no ProjectedUV binding
		std::uint32_t projectedNoiseSlot = ~0u;  // MaterialPortRules::projectedNoiseSlot
		Api::ProgramFamilyContribution::Records records;
	};
	using ProgramFamilyRulesTable = std::array<ProgramFamilyRules, kProgramFamilies + 1>;

	using ProgramFamilySet = std::array<Api::ProgramFamilyContribution, kProgramFamilies>;

	// After the material ports. Fatal if a family is missing, or its shader type has no material port.
	void ResolveProgramFamilies(const ProgramFamilySet& a_registered);
	const ProgramFamilySet& ProgramFamilies();
	inline const Api::ProgramFamilyContribution& ProgramFamilyOf(Api::ProgramFamily a_family) { return ProgramFamilies()[static_cast<std::size_t>(a_family)]; }
	// The family whose programs use a_shaderType, or Count.
	Api::ProgramFamily FamilyOfShader(std::uint8_t a_shaderType);

	const ProgramFamilyRulesTable& FamilyRulesTable();
	inline const ProgramFamilyRules& FamilyRules(std::uint32_t a_rasterFlags)
	{
		return FamilyRulesTable()[static_cast<std::size_t>(KeyFamily(a_rasterFlags))];
	}
	const ProgramFamilyRules& FamilyRulesOfKind(std::uint8_t a_kind);
}
