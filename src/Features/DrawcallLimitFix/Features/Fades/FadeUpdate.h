#pragma once

// A CPU port of OnVisible for BSFadeNode, BSLeafAnimNode and BSTreeNode (AE 1.6.1170), instruction for instruction, with MINSS/MAXSS and
// unordered comparisons. Any thread: it reads only its arguments.
//
// The CPU pipeline runs it, and the GPU pipeline runs FadeUpdate.hlsli. Keep the two the same: FadeUpdateTests.cpp builds the shader's
// text as C++ and compares them to the bit.
//
// The LOD step's distance scale needs the engine's logf and powf, so the static row carries it (FadeRootStatic::lodScale).

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Scene/Model/Records.h"

#include <cstdint>

namespace DCLF::FadeState
{
	/** @brief MINSS a, b: a when a < b, else b (b when either is NaN). */
	inline float MinSS(float a_a, float a_b) { return a_a < a_b ? a_a : a_b; }
	/** @brief MAXSS a, b: a when a > b, else b. */
	inline float MaxSS(float a_a, float a_b) { return a_a > a_b ? a_a : a_b; }
	/** @brief UCOMISS's ZF: equal, or unordered. */
	inline bool UnorderedEqual(float a_a, float a_b) { return !(a_a < a_b) && !(a_a > a_b); }

	/** @brief For a frame that has the root's bound in view. Returns kFadeVerdict* bits. */
	std::uint32_t OnVisible(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame);
	/** @brief The animation job's fade update, repeated a_updates times. */
	void AnimatedUpdate(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame, std::uint32_t a_updates);

	/**
	 * @brief What the engine's next OnVisible does to a node's fade and faded-in flag, and whether it draws the node (the verdict). The engine
	 * updates before it draws, so a seed carries the result and the first render shows the engine's fade. a_state may be a_root's.
	 */
	void FirstUpdate(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame);
}
