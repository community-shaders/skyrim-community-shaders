#pragma once

// The main pass an object is bound with: the one GetRenderPasses would register, made from the mirror's records. Pure.

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

namespace SceneRenderer
{
	struct FrameGlobals;

	/** @brief derived is the cache entry to store. */
	struct MembershipPass
	{
		bool ok = false;  // for cases not modelled, such as a translucent layer
		MembershipDerived derived;
		AccumulatedPass pass;
	};
	/** @brief Reuses a_cached when its witnesses match. */
	MembershipPass MakeMembershipPass(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached);
	/** @brief a_leaf's layer: its property's pass with hint 12. */
	MembershipPass MakeMembershipLayerPass(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached);
	/** @brief What a fading object takes once its fade settles. */
	MembershipPass MakeSettledMembershipPass(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached);
	/** @brief The frame globals the passes read. A change rebinds every object. */
	std::uint32_t MembershipWitness(const FrameGlobals& a_globals);
}
