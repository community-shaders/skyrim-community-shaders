#include "ShadowCasterFlagFix.h"

void ShadowCasterFlagFix::Install()
{
	stl::write_vfunc<0x2B, BSLightingShaderProperty_GetRenderPasses_ShadowMapOrMask>(RE::VTABLE_BSLightingShaderProperty[0]);
}

bool ShadowCasterFlagFix::CastsShadows(const RE::BSShaderProperty* property)
{
	using enum RE::BSShaderProperty::EShaderPropertyFlag;

	return property->flags.all(kCastShadows);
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
	if (IsShadowMapPass(renderMode) && !CastsShadows(property))
		return nullptr;
	return passes;
}
