#pragma once

#include <ORGModuleServices/Async/CountedSet.h>

#include "SceneRenderer/Scene/Model/Records.h"

// Each slot's shadow inputs, and the textures and pipeline keys they name.

namespace SceneRenderer::Scene
{
	struct CoordinatorShadowSets
	{
		struct ShadowInputs
		{
			ID3D11ShaderResourceView* diffuse = nullptr;
			std::uint64_t vertexDesc = 0;
			std::uint32_t technique = 0;
			std::uint32_t flags = kObjectNoShadow;  // so a free slot counts nothing
			std::array<std::uint32_t, kOcclusionViews> occlusionTechnique{};
			bool operator==(const ShadowInputs&) const = default;
		};
		bool shadowIndexNeedsRebuild = true;
		std::vector<std::uint32_t> shadowDirtySlots;  // written or freed since. Their inputs need not differ
		std::vector<ShadowInputs> shadowIndexedInputs;
		// Of the casters and occluders. The tables take the views that come and go, and the keys' lists when one did.
		org::async::CountedSet<ID3D11ShaderResourceView*> shadowTextures;
		using ShadowKeySet = org::async::CountedSet<ShadowPipelineKey, ShadowPipelineKeyHash>;
		ShadowKeySet shadowKeys;
		std::array<ShadowKeySet, kOcclusionViews> occlusionKeys;
	};
}
