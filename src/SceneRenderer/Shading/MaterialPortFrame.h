#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include <d3d11.h>
#include <winrt/base.h>

#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Shading/MaterialPortVanilla.h"

namespace SceneRenderer::MaterialPort
{
	/**
	 * @brief Everything a record reads from the frame. Frames with equal witnesses make equal records. The values that
	 * alternate every frame, the transform buffer and the character light's target, are left out on purpose.
	 */
	struct FrameComponentsWitness
	{
		// 5 vanilla words, the contributors' active bits and their witness words
		std::array<std::uint32_t, 6 + Extensions::kMaterialContributorWitnessWords> words{};
		bool operator==(const FrameComponentsWitness&) const = default;
	};

	/** @brief References on the views a frame's sources hand out. Records name them as bare pointers, so what keeps a record keeps this. */
	struct FrameViewHold
	{
		std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> views;
		std::vector<std::shared_ptr<const void>> contributors;  // the samples' held tables
	};

	/** @brief What SetupMaterial reads per frame, sampled in the game half. */
	struct MaterialFrame
	{
		VanillaFrame vanilla;
		Extensions::MaterialContributorSamples contributors;
		FrameComponentsWitness components;
		std::shared_ptr<const FrameViewHold> held;
	};

	FrameComponentsWitness WitnessOf(const VanillaFrame& a_vanilla, const Extensions::MaterialContributorSamples& a_contributors);
}
