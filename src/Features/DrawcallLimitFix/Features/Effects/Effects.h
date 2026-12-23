#pragma once

// The Effects feature draws BSEffectShaderProperty objects through DCLF (dclf-architecture.md, "The Effect shader in the forward epoch",
// "Opaque effects"). Blended meshes go in the forward epoch's sort, decals in the decal groups, and opaque ones through decal group 1.
//
// The Effect port itself is split across files. EffectMaterial.cpp holds the material port, EffectDescriptors.cpp the descriptors
// and variants, EffectPrograms.cpp the shader programs, EffectFrame.cpp the frame inputs, and EffectWrites.cpp the write hooks.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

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
	/** @brief The base colour and its scale of an effect whose texture has a particle light config. Leaves a_colour as it is for any other. */
	void EffectLightColour(const RE::BSShaderProperty& a_property, float (&a_colour)[4]);
	/** @brief Whether EffectLightColour gives a_property's colour. */
	bool EffectLights(const RE::BSShaderProperty& a_property);
	void RegisterPrograms(Api::InstallContext& a_context);
	void RegisterFrame(Api::InstallContext& a_context);
	void InstallWrites();
}
