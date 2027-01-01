#pragma once

// Object and terrain LOD, drawn by DCLF from the terrain manager's blocks under TES::lodLandRoot.
// Core owns the LOD fades and the IsLodLand and IsLodObject predicates.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

namespace DCLF::Features::Lod
{
	// Drawn by a view's faces in the engine's place while both classes are on and the swaps are gated.
	inline constexpr Api::ViewRoot kOwnedRoot = Api::ViewRoot::LodLandAndObjects;

	Api::Feature Feature();
}
