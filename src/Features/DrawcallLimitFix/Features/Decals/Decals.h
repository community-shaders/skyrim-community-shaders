#pragma once

// The engine's decals (accumulation hints 2 and 3) and multi-index shapes' layers (hint 12), drawn in decal groups after the opaque draws, each
// in the engine's draw order.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <string>

namespace DCLF::Features::Decals
{
	// Group g uses slot Fixed(g - 1), matching BuildDrawsCS. Features/Manifest.cpp checks them.
	inline constexpr Api::MainRangeSlot kOpaqueRange = Api::MainRangeSlot::Fixed0;
	inline constexpr Api::MainRangeSlot kBlendedRange = Api::MainRangeSlot::Fixed1;
	inline constexpr Api::MainRangeSlot kLayerRange = Api::MainRangeSlot::Fixed2;

	Api::Feature Feature();

	void InstallDecalHooks();
	const void* DecalNodeRtti();

	Api::CoordinatorComponentId RegisterOrder(Api::InstallContext& a_context);
	void UnplacedLines(const Api::CoordinatorComponentContext& a_context, std::string& a_text);
}
