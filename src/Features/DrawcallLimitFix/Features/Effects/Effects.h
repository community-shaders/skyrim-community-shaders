#pragma once

// Draws BSEffectShaderProperty objects: blended meshes in
// the forward epoch's sort, decals in the decal groups, and opaque ones through decal group 1.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>
#include <utility>

namespace DCLF::Features::Effects
{
	Api::Feature Feature();

	void RegisterReport(Api::InstallContext& a_context);

	void RegisterPort(Api::InstallContext& a_context);
	void CaptureEffectProperty(const Api::MaterialPortCapture& a_capture);
	void SampleEffectShading(Api::MaterialPortShading& a_shading);
	const void* EffectEmissive(const RE::BSShaderProperty& a_property);
	/** @brief The base colour and its scale of an effect whose texture has a particle light config. Any other leaves a_colour as it is. */
	void EffectLightColour(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial& a_material, float (&a_colour)[4]);
	/** @brief Whether EffectLightColour gives a_property's colour. */
	bool EffectLights(const RE::BSShaderProperty& a_property);
	void RegisterPrograms(Api::InstallContext& a_context);
	void RegisterFrame(Api::InstallContext& a_context);
	void InstallWrites();
}
