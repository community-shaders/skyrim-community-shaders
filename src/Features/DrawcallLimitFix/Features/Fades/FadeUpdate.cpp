// Includes nothing of the engine, so FadeUpdateTests.cpp can build it beside FadeUpdate.hlsli.

#include "Features/DrawcallLimitFix/Features/Fades/FadeUpdate.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace DCLF::FadeState
{
	namespace
	{
		std::uint32_t TypeOf(const FadeNodeState& a_state) { return (a_state.levels >> 8) & kFadeLodTypeMask; }

		/**
		 * @brief The engine's test for a root its last cull missed, with the 32-bit wraparound. The counter counts game updates, of which a render can
		 * stand for several.
		 */
		bool Missed(const FadeNodeState& a_state, const FadeFrame& a_frame)
		{
			return static_cast<std::int32_t>(static_cast<std::uint32_t>(a_frame.counter) - static_cast<std::uint32_t>(a_state.lastVisible)) > static_cast<std::int32_t>(a_frame.updates);
		}
		/** @brief More than 20 counts before the updates this render stands for. */
		bool LongUnseen(const FadeNodeState& a_state, const FadeFrame& a_frame)
		{
			return a_state.lastVisible < static_cast<std::int32_t>(static_cast<std::uint32_t>(a_frame.counter) - (19u + a_frame.updates));
		}

		/** @brief Also writes the LOD metric and the unscaled distance. */
		float FadeValue(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame, float& a_distance)
		{
			const std::uint32_t type = TypeOf(a_state);
			const float divisor = a_frame.divisors[type];
			float scale;
			if (divisor > 0.0f) {
				scale = a_frame.lodAdjust / divisor;
			} else {
				scale = a_frame.defaultScale;
				if (type != 6) {
					a_state.flags |= kFadeFlagFadedIn;
					a_state.currentFade = 1.0f;
				}
			}
			const float dy = a_centre[1] - a_frame.eye[1];
			const float dx = a_centre[0] - a_frame.eye[0];
			const float dz = a_centre[2] - a_frame.eye[2];
			const float sum = (dy * dy + dx * dx) + dz * dz;
			const float distance = std::sqrt(sum);
			a_distance = distance;
			const float x = distance * scale;
			const float nearDistance = a_frame.distanceMult * a_root.nearDistance;
			float value = a_frame.one;
			if (x > nearDistance && a_frame.lodUpdates)
				value = a_frame.one - (x - nearDistance) / (a_frame.distanceMult * a_root.farDistance - nearDistance);
			a_state.previousMetric = a_state.metric;
			a_state.metric = x * a_frame.metricScale;
			if (a_frame.overridden)
				a_state.metric = a_frame.metricOverride;
			return value;
		}

		/** @brief a_state153 is the node's byte +0x153, which has its type. */
		std::uint8_t LevelAt(const FadeRootStatic& a_root, std::uint8_t a_state153, float a_distance, const FadeFrame& a_frame)
		{
			const float scale = a_root.lodScale;
			const bool tree = (a_state153 & kFadeLodTypeMask) == 4 && (a_root.bits & kFadeRootTreeThresholds);
			const float farThreshold = tree ? a_frame.treeLodFar : a_frame.lodFar;
			const float nearThreshold = tree ? a_frame.treeLodNear : a_frame.lodNear;
			float farDistance = farThreshold * scale;
			if (farThreshold > 0.0f)
				farDistance = MaxSS(a_frame.lodMinimum, farDistance);
			float nearDistance = nearThreshold * scale;
			if (nearThreshold > 0.0f)
				nearDistance = MaxSS(a_frame.lodMinimum, nearDistance);
			return a_distance > farDistance ? 1 : (a_distance <= nearDistance ? 3 : 2);
		}

		std::uint8_t WithTransition(std::uint8_t a_state153, std::uint32_t a_transition)
		{
			return static_cast<std::uint8_t>((a_state153 & ~kFadeTransitionMask) | a_transition);
		}

		void LodStep(FadeNodeState& a_state, const FadeRootStatic& a_root, float a_distance, const FadeFrame& a_frame)
		{
			std::uint8_t l152 = static_cast<std::uint8_t>(a_state.levels);
			std::uint8_t l153 = static_cast<std::uint8_t>(a_state.levels >> 8);
			std::uint8_t level = l152 & 0xF;
			l152 = static_cast<std::uint8_t>((l152 & 0xF) | (l152 << 4));
			l153 &= static_cast<std::uint8_t>(~kFadeTransitionMoved);
			if (((l153 & kFadeTransitionMask) == kFadeTransitionSettled && UnorderedEqual(a_frame.one, a_state.currentFade)) || !a_frame.lodUpdates)
				level = LevelAt(a_root, l153, a_distance, a_frame);
			if (LongUnseen(a_state, a_frame) || !a_frame.lodUpdates) {
				l152 = static_cast<std::uint8_t>((l152 & 0xF0) | level);
				l153 = WithTransition(l153, kFadeTransitionSettled);
			} else {
				std::uint8_t state = l153;
				const std::uint32_t transition = state & kFadeTransitionMask;
				if (transition > kFadeTransitionSettled) {
					state = WithTransition(state, kFadeTransitionUp);
					a_state.blend = MinSS(a_frame.deltaTime / a_frame.blendTime + a_state.blend, a_frame.one);
					if (UnorderedEqual(a_state.blend, a_frame.one)) {
						l152 = static_cast<std::uint8_t>((l152 & 0xF0) | ((l152 + 1) & 0xF));
						state = WithTransition(state, kFadeTransitionSettled | kFadeTransitionMoved);
					}
				} else if (transition < kFadeTransitionSettled) {
					state = WithTransition(state, kFadeTransitionDown);
					a_state.blend = MaxSS(a_state.blend - a_frame.deltaTime / a_frame.blendTime, 0.0f);
					if (UnorderedEqual(a_state.blend, 0.0f))
						state = WithTransition(state, kFadeTransitionSettled | kFadeTransitionMoved);
				} else {
					const std::uint8_t previous = l152 >> 4;
					if (previous < level) {
						a_state.blend = 0.0f;
						state = WithTransition(state, kFadeTransitionUpNext | kFadeTransitionMoved);
					} else if (previous > level) {
						a_state.blend = 1.0f;
						state = WithTransition(state, kFadeTransitionDownNext | kFadeTransitionMoved);
						l152 = static_cast<std::uint8_t>((l152 & 0xF0) | level);
					}
				}
				l153 = state;
			}
			a_state.levels = (a_state.levels & 0xFFFF0000u) | l152 | (std::uint32_t(l153) << 8);
		}

		void FadeUpdate(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], float a_amount, const FadeFrame& a_frame)
		{
			float distance = 0.0f;
			const float value = FadeValue(a_state, a_root, a_centre, a_frame, distance);
			if (a_state.flags & kFadeFlagLodInUpdate)
				LodStep(a_state, a_root, distance, a_frame);
			const std::uint32_t type = TypeOf(a_state);
			if (type != 8 && LongUnseen(a_state, a_frame) && a_frame.snapRadiusLimit > a_state.snapRadius) {
				if (value > a_frame.fadeInAbove || ((a_state.flags & kFadeFlagFadedIn) && value > a_frame.fadeOutBelow)) {
					a_state.flags |= kFadeFlagFadedIn;
					a_state.currentFade = 1.0f;
				} else {
					a_state.currentFade = 0.0f;
					a_state.flags &= ~kFadeFlagFadedIn;
				}
			}
			const bool alwaysOut = ((a_root.bits >> kFadeRootBitsShift) & 1u) != 0;
			const float one = a_frame.one;
			if (!alwaysOut) {
				const bool fadedIn = (a_state.flags & kFadeFlagFadedIn) != 0;
				if (fadedIn && (!UnorderedEqual(a_amount, one) || !UnorderedEqual(one, a_state.amountFade))) {
					// Toward fadeAmount (a script's fade), or past the snap threshold.
					const float step = MinSS(a_frame.deltaTime / a_frame.amountTime, a_frame.stepMax);
					float fade;
					if (a_amount > a_frame.amountSnapAbove) {
						fade = a_amount - a_frame.amountSnapOffset;
					} else {
						const float last = a_state.amountFade;
						fade = a_amount >= last ? MinSS(last + step, a_amount) : MaxSS(last - step, a_amount);
					}
					a_state.currentFade = fade;
					a_state.amountFade = fade;
					return;
				}
				const float current = a_state.currentFade;
				const bool fadeIn = (!fadedIn && value > a_frame.fadeInAbove) || (current > 0.0f && current < one && value > a_frame.fadeOutBelow);
				if (fadeIn) {
					if (Missed(a_state, a_frame) && type != 8) {
						a_state.currentFade = 1.0f;
						a_state.flags |= kFadeFlagFadedIn;
						return;
					}
					const float fade = MinSS(MinSS(a_frame.deltaTime / a_frame.fadeInTime, a_frame.stepMax) + a_state.currentFade, one);
					a_state.currentFade = fade;
					if (fade < one)
						return;
					a_state.flags |= kFadeFlagFadedIn;
					return;
				}
			}
			// Fading out, or nothing.
			if (!(a_state.flags & kFadeFlagFadedIn) || !(alwaysOut || value < a_frame.fadeOutBelow)) {
				const float current = a_state.currentFade;
				if (!(current > 0.0f) || !(current < one))
					return;
				if (!alwaysOut && !(value < a_frame.fadeInAbove))
					return;
			}
			if (Missed(a_state, a_frame) && type != 8) {
				a_state.currentFade = 0.0f;
			} else {
				const float fade = MaxSS(a_state.currentFade - MinSS(a_frame.deltaTime / a_frame.fadeOutTime, a_frame.stepMax), 0.0f);
				a_state.currentFade = fade;
				if (fade > 0.0f)
					return;
			}
			a_state.flags &= ~kFadeFlagFadedIn;
		}

		/** @brief BSFadeNode::OnVisible for a process with cameraRelatedUpdates. True when it goes on into the children. */
		bool FadeNodeOnVisible(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame)
		{
			const float amount = a_root.fadeAmount;
			if (!a_frame.fadesOn)
				return true;
			if ((a_state.flags & kFadeFlagSettled) && UnorderedEqual(a_frame.one, amount) && UnorderedEqual(a_frame.one, a_state.currentFade))
				return true;
			if (TypeOf(a_state) == 6 && !a_frame.overridden) {
				float distance = 0.0f;
				FadeValue(a_state, a_root, a_centre, a_frame, distance);
				if (!a_frame.lodUpdates) {
					a_state.flags |= kFadeFlagFadedIn;
					a_state.currentFade = 1.0f;
				}
				if (!(a_state.flags & kFadeFlagFadedIn)) {
					if (Missed(a_state, a_frame)) {
						a_state.currentFade = 1.0f;
						a_state.flags |= kFadeFlagFadedIn;
					} else {
						const float fade = MinSS(MinSS(a_frame.deltaTime / a_frame.fadeInTime, a_frame.stepMax) + a_state.currentFade, a_frame.one);
						a_state.currentFade = fade;
						if (!(fade < a_frame.one))
							a_state.flags |= kFadeFlagFadedIn;
					}
				}
				a_state.lastVisible = a_frame.counter;
				return true;
			}
			FadeUpdate(a_state, a_root, a_centre, amount, a_frame);
			a_state.lastVisible = a_frame.counter;
			return a_state.currentFade > 0.0f && !UnorderedEqual(amount, 0.0f);
		}
	}

	void AnimatedUpdate(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame, std::uint32_t a_updates)
	{
		FadeFrame frame = a_frame;
		std::copy_n(a_frame.animEye, 3, frame.eye);
		frame.lodAdjust = a_frame.animLodAdjust;
		frame.counter = a_frame.animCounter;
		frame.deltaTime = a_frame.animDeltaTime;
		frame.stepMax = a_frame.animStepMax;
		for (std::uint32_t u = 0; u < a_updates; ++u)
			FadeUpdate(a_state, a_root, a_centre, a_root.fadeAmount, frame);
	}

	std::uint32_t OnVisible(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame)
	{
		std::uint32_t verdict = kFadeVerdictInView;
		const std::uint32_t plan = a_root.bits & kFadeRootPlanMask;
		if (plan == kFadeRootOther)
			return verdict | kFadeVerdictDrawn;
		// BSTreeNode::OnVisible: nothing at all above the height limit.
		if (plan == kFadeRootTree && a_centre[2] - a_frame.treeHeightBase > a_frame.treeHeightLimit)
			return verdict | kFadeVerdictAboveLimit;
		verdict |= kFadeVerdictServiced;
		// BSLeafAnimNode::OnVisible: its LOD step first.
		if ((plan == kFadeRootLeaf || plan == kFadeRootTree) && a_frame.lodUpdates) {
			float distance = 0.0f;
			FadeValue(a_state, a_root, a_centre, a_frame, distance);
			LodStep(a_state, a_root, distance, a_frame);
			a_state.lastVisible = a_frame.counter;
		}
		const bool drawn = FadeNodeOnVisible(a_state, a_root, a_centre, a_frame);
		// BSTreeNode::OnVisible's LOD fix-up.
		if (plan == kFadeRootTree && (a_root.bits & kFadeRootTreeLod)) {
			a_state.levels = (a_state.levels & ~(kFadeTransitionMask << 8)) | (kFadeTransitionSettled << 8);
			a_state.blend = 0.0f;
		}
		return verdict | (drawn ? kFadeVerdictDrawn : 0u);
	}

	void FirstUpdate(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame)
	{
		// No camera updates nothing. With fades off the engine still draws the node, whatever its fade.
		if (a_frame.lodAdjust == 0.0f)
			return;
		// OnVisible on a copy, which keeps the metric and LOD fields out.
		FadeNodeState next = a_state;
		a_state.verdict = OnVisible(next, a_root, a_centre, a_frame) & (kFadeVerdictServiced | kFadeVerdictDrawn);
		a_state.currentFade = next.currentFade;
		a_state.flags = (a_state.flags & ~kFadeFlagFadedIn) | (next.flags & kFadeFlagFadedIn);
	}
}
