#include "ShadowCasterFlagFix.h"

#include "ShadowCascadeCacheFix.h"
#include "Utils/NativeHooks.h"

void ShadowCasterFlagFix::Install()
{
	stl::write_vfunc<0x2B, BSLightingShaderProperty_GetRenderPasses_ShadowMapOrMask>(RE::VTABLE_BSLightingShaderProperty[0]);
	NativeHooks::ReplacedBy<BSLightingShaderProperty_GetRenderPasses_ShadowMapOrMask>("the shadow views' caster rules (Extensions/ShadowViews)");
}

bool ShadowCasterFlagFix::CastsShadows(const RE::BSShaderProperty* property)
{
	using enum RE::BSShaderProperty::EShaderPropertyFlag;

	return property->flags.all(kCastShadows);
}

bool ShadowCasterFlagFix::IsTerrain(const RE::BSShaderProperty* property)
{
	using enum RE::BSShaderMaterial::Feature;
	const auto* material = property->material;
	if (!material)
		return false;
	const auto feature = material->GetFeature();
	return feature == kMultiTexLand || feature == kMultiTexLandLODBlend;
}

bool ShadowCasterFlagFix::IsShadowMapPass(uint32_t renderMode)
{
	using enum RE::BSShaderAccumulator::RENDER_MODE;

	switch (static_cast<RE::BSShaderAccumulator::RENDER_MODE>(renderMode)) {
	case kShadowMapPlain:
	case kShadowMapClamped:
	case kShadowMapPb:
		return true;
	default:
		return false;
	}
}

RE::BSShaderProperty::RenderPassArray* ShadowCasterFlagFix::BSLightingShaderProperty_GetRenderPasses_ShadowMapOrMask::thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry, uint32_t renderMode, RE::BSShaderAccumulator* accumulator)
{
	// The original still runs for its per-frame pass list bookkeeping, matching the engine's own early out for non-casters.
	auto* passes = func(property, geometry, renderMode, accumulator);
	if (IsShadowMapPass(renderMode)) {
		if (!CastsShadows(property))
			return nullptr;
		// Terrain Shadows already shadows the far cascade's range from the heightmap.
		if (IsTerrain(property) && ShadowCascadeCacheFix::SkipsTerrain(accumulator))
			return nullptr;
	}
	return passes;
}
