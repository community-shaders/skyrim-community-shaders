#pragma once

// Pure functions of the capture records, safe on any thread.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <cstdint>

namespace SceneRenderer
{
	struct LightingDescriptors;
	enum class Ineligible : std::uint8_t;
	namespace Api
	{
		class InstallContext;
	}
	namespace SceneCapture
	{
		struct PropertyRecord;
		struct LeafView;
	}
}

namespace DCLF::Features::Effects
{
	/** @brief As GetRenderPasses (AE 106876) and its descriptor build (AE 106881). Returns why the pass is not drawn, or None. */
	Ineligible DeriveEffectDescriptors(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf, LightingDescriptors& a_out);

	/**
	 * @brief A sky-object pass (property flag bit 45) under the sky root, which GetRenderPasses gives hint 0x12 and the sky family draws at the head
	 * of geometry group 13. EffectVariant for a pass that is not one or is not ported.
	 */
	Ineligible DeriveSkyEffectDescriptors(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf, LightingDescriptors& a_out);

	/** @brief Needs the property's kSkinned, a skinned vertex description (AE 106881) and a skin instance. */
	bool EffectSkinned(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf);
}
