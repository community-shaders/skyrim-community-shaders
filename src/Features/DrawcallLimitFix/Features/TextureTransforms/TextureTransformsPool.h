#pragma once

// Parts of the frame row set that its stats line shares. Included by TextureTransformsPool.cpp and the report only.

#include "Features/DrawcallLimitFix/Features/TextureTransforms/TextureTransforms.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "Features/DrawcallLimitFix/Integrations/LinearLighting/LinearLighting.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace DCLF::Features::TextureTransforms
{
	// A declared frame variable, read off the material by the game half at a ticket's frame start: the publication the render installed
	// holds the materials, released no earlier than the next capture. a_space is Linear Lighting's working space this frame, null while it is off.
	inline void ReadVariable(const TextureTransformList::Entry& a_entry, const Integrations::LinearLighting::WorkingSpace* a_space, float (&a_values)[4])
	{
		const auto* components = a_entry.components;
		const auto* bytes = reinterpret_cast<const std::byte*>(a_entry.material);
		for (std::size_t c = 0; c < 4; ++c)
			std::memcpy(&a_values[c], bytes + components[c].source, sizeof(float));
		// Linear Lighting converts the colour before the scale, as its upload hook does.
		if (a_space && a_entry.workingColour)
			Integrations::LinearLighting::ToWorking(*a_space, a_values);
		for (std::size_t c = 0; c < 4; ++c) {
			if (const auto& component = components[c]; component.scale != Api::MaterialFrameComponent::kNoScale) {
				float scale;
				std::memcpy(&scale, bytes + component.scale, sizeof(scale));
				a_values[c] = scale * a_values[c];
			}
		}
	}

	// The line's counts every frame, at the end of the producer's sample.
	void CountPoolLine(std::size_t a_count, std::uint64_t a_changed, std::uint64_t a_refused, std::size_t a_variables, std::uint64_t a_variablesChanged);
}
