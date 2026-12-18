#pragma once

// The main pass an object is bound with: the one the engine's GetRenderPasses would register for it, made from the mirror's records.

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/SceneSet.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"

#include <cstdint>

namespace DCLF
{
	struct FrameGlobals;

	/** @brief A membership pass, plus the derivation cache entry to store. */
	struct MembershipPass
	{
		bool ok = false;  // false for cases not modelled, such as a translucent layer
		MembershipDerived derived;
		AccumulatedPass pass;
	};
	/** @brief The pass an object is bound with. Pure. Reuses a_cached when its witnesses match. */
	MembershipPass MakeMembershipPass(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached);
	/** @brief The pass of a_leaf's layer, its property's pass with hint 12. */
	MembershipPass MakeMembershipLayerPass(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached);
	/** @brief The pass a fading object takes once its fade settles. */
	MembershipPass MakeSettledMembershipPass(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached);
	/** @brief The frame globals a membership pass reads. A change rebinds every object. */
	std::uint32_t MembershipWitness(const FrameGlobals& a_globals);
}
