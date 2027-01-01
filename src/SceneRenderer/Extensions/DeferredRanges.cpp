#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/Refuse.h"

namespace SceneRenderer::Extensions
{
	namespace
	{
		// Written only during InstallFeatures.
		DeferredRangeSet rangeTable{};
	}

	void ResolveDeferredRanges(const DeferredRangeSet& a_registered)
	{
		for (std::size_t r = 0; r < kDeferredRanges; ++r) {
			const auto& registered = a_registered[r];
			if (registered.slot == Api::DeferredRangeSlot::Count)
				Refuse("no feature registered deferred range {}", r);
			const auto& family = ProgramFamilyOf(registered.family);
			if (family.build != Api::ProgramBuild::DeferredRanges)
				Refuse("deferred range {} draws program family {}, which is not built for the deferred ranges", registered.name, family.name);
			if (!registered.target || registered.variants == 0 || registered.variants > Api::kDeferredRangeVariants)
				Refuse("deferred range {} has no targets, or {} target sets (1 to {})", registered.name, registered.variants, Api::kDeferredRangeVariants);
			if ((registered.alternateKey == nullptr) != (registered.alternate == nullptr))
				Refuse("deferred range {} has only one of its alternate programs' key and choice", registered.name);
		}
		rangeTable = a_registered;
	}

	const DeferredRangeSet& DeferredRanges() { return rangeTable; }

	DeferredDraws DeferredDrawsOf(const PipelineKey& a_key)
	{
		DeferredDraws out;
		if (!FamilyRules(a_key.rasterFlags).deferredRanges)
			return out;
		const Api::ProgramFamily family = KeyFamily(a_key.rasterFlags);
		for (std::size_t r = 0; r < kDeferredRanges; ++r) {
			const auto& entry = rangeTable[r];
			std::uint8_t reference = 0;
			if (entry.family != family || !entry.draws(a_key, reference))
				continue;
			out.ranges |= 1u << r;
			out.stencilRef[r] = reference;
		}
		return out;
	}
}
