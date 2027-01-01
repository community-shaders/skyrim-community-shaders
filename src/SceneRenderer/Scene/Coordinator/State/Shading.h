#pragma once

// The slots named for the next frame's shading sample, and LOD fade changes.

namespace SceneRenderer::Scene
{
	struct CoordinatorShading
	{
		std::vector<ShadingItem> shadingNamed;
		bool shadingNamedAll = false;               // NameShadingEvents named every slot once
		Extensions::EmissiveScale shadingEmissive;  // also scales the emissive colours of slots with its bit
		EmissiveUnits shadingUnits;                 // of every named slot's emissive colour
		std::vector<const void*> lodFadeChanged;
	};
}
