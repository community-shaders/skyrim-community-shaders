#ifndef DRAWCALLLIMITFIX_FADEUPDATE_HLSLI
#define DRAWCALLLIMITFIX_FADEUPDATE_HLSLI

// The engine's fade OnVisible, as Features/Fades/FadeUpdate.cpp has it, instruction for instruction. Keep the two the same:
// tests/DrawcallLimitFixCPU/FadeUpdateTests.cpp builds this text as C++ and compares them to the bit. So use only scalars, the
// members of a float3 and the operators C++ has too, and write inout or out directly before the parameter's type.

#include "SceneRenderer/FadeRoots.hlsli"

static const uint kFadeRootPlanMask = 0x3u;            // Mirrors kFadeRootPlanMask
static const uint kFadeRootFade = 0;                   // Mirrors kFadeRootFade
static const uint kFadeRootLeaf = 1;                   // Mirrors kFadeRootLeaf
static const uint kFadeRootTree = 2;                   // Mirrors kFadeRootTree
static const uint kFadeRootOther = 3;                  // Mirrors kFadeRootOther
static const uint kFadeRootBitsShift = 8;              // Mirrors kFadeRootBitsShift
static const uint kFadeRootTreeLod = 1u << 16;         // Mirrors kFadeRootTreeLod
static const uint kFadeRootTreeThresholds = 1u << 17;  // Mirrors kFadeRootTreeThresholds

// Set by the caller.
static FadeFrame F;

// MINSS and MAXSS semantics. UCOMISS equality means equal or unordered.
float MinSS(float a, float b) { return a < b ? a : b; }
float MaxSS(float a, float b) { return a > b ? a : b; }
bool UnorderedEqual(float a, float b) { return !(a < b) && !(a > b); }

uint TypeOf(FadeNodeState s) { return (s.Levels >> 8) & kFadeLodTypeMask; }
// The counter counts game updates. A root the last render drew was last visible Updates counts ago, so only more is a missed cull.
bool Missed(FadeNodeState s) { return int(uint(F.Counter) - uint(s.LastVisible)) > int(F.Updates); }
bool LongUnseen(FadeNodeState s) { return s.LastVisible < int(uint(F.Counter) - (19u + F.Updates)); }
float Divisor(uint a_type) { return F.Divisors[a_type >> 2][a_type & 3]; }

// Also writes the LOD metric and the unscaled distance.
float FadeValue(inout FadeNodeState s, FadeRootStatic r, float3 c, out float distance)
{
	const uint type = TypeOf(s);
	const float divisor = Divisor(type);
	precise float scale;
	if (divisor > 0.0f) {
		scale = F.LodAdjust / divisor;
	} else {
		scale = F.DefaultScale;
		if (type != 6) {
			s.Flags |= kFadeFlagFadedIn;
			s.CurrentFade = 1.0f;
		}
	}
	precise float dy = c.y - F.Eye.y;
	precise float dx = c.x - F.Eye.x;
	precise float dz = c.z - F.Eye.z;
	precise float sum = (dy * dy + dx * dx) + dz * dz;
	precise float d = sqrt(sum);
	distance = d;
	precise float x = d * scale;
	precise float nearDistance = F.DistanceMult * r.NearDistance;
	precise float value = F.One;
	if (x > nearDistance && F.LodUpdates != 0)
		value = F.One - (x - nearDistance) / (F.DistanceMult * r.FarDistance - nearDistance);
	s.PreviousMetric = s.Metric;
	s.Metric = x * F.MetricScale;
	if (F.Overridden != 0)
		s.Metric = F.MetricOverride;
	return value;
}

// The node's byte +0x153 with another transition.
uint WithTransition(uint a_state153, uint a_transition) { return (a_state153 & ~kFadeTransitionMask) | a_transition; }

void LodStep(inout FadeNodeState s, FadeRootStatic r, float distance)
{
	uint l152 = s.Levels & 0xFFu;
	uint l153 = (s.Levels >> 8) & 0xFFu;
	uint level = l152 & 0xFu;
	l152 = ((l152 & 0xFu) | (l152 << 4)) & 0xFFu;
	l153 &= ~kFadeTransitionMoved;
	if (((l153 & kFadeTransitionMask) == kFadeTransitionSettled && UnorderedEqual(F.One, s.CurrentFade)) || F.LodUpdates == 0) {
		const bool tree = (l153 & kFadeLodTypeMask) == 4u && (r.Bits & kFadeRootTreeThresholds) != 0;
		const float farThreshold = tree ? F.TreeLodFar : F.LodFar;
		const float nearThreshold = tree ? F.TreeLodNear : F.LodNear;
		precise float farDistance = farThreshold * r.LodScale;
		if (farThreshold > 0.0f)
			farDistance = MaxSS(F.LodMinimum, farDistance);
		precise float nearDistance = nearThreshold * r.LodScale;
		if (nearThreshold > 0.0f)
			nearDistance = MaxSS(F.LodMinimum, nearDistance);
		level = distance > farDistance ? 1u : (distance <= nearDistance ? 3u : 2u);
	}
	if (LongUnseen(s) || F.LodUpdates == 0) {
		l152 = (l152 & 0xF0u) | level;
		l153 = WithTransition(l153, kFadeTransitionSettled);
	} else {
		uint state = l153;
		const uint transition = state & kFadeTransitionMask;
		if (transition > kFadeTransitionSettled) {
			state = WithTransition(state, kFadeTransitionUp);
			precise float blend = F.DeltaTime / F.BlendTime + s.Blend;
			s.Blend = MinSS(blend, F.One);
			if (UnorderedEqual(s.Blend, F.One)) {
				l152 = (l152 & 0xF0u) | ((l152 + 1u) & 0xFu);
				state = WithTransition(state, kFadeTransitionSettled | kFadeTransitionMoved);
			}
		} else if (transition < kFadeTransitionSettled) {
			state = WithTransition(state, kFadeTransitionDown);
			precise float blend = s.Blend - F.DeltaTime / F.BlendTime;
			s.Blend = MaxSS(blend, 0.0f);
			if (UnorderedEqual(s.Blend, 0.0f))
				state = WithTransition(state, kFadeTransitionSettled | kFadeTransitionMoved);
		} else {
			const uint previous = l152 >> 4;
			if (previous < level) {
				s.Blend = 0.0f;
				state = WithTransition(state, kFadeTransitionUpNext | kFadeTransitionMoved);
			} else if (previous > level) {
				s.Blend = 1.0f;
				state = WithTransition(state, kFadeTransitionDownNext | kFadeTransitionMoved);
				l152 = (l152 & 0xF0u) | level;
			}
		}
		l153 = state;
	}
	s.Levels = (s.Levels & 0xFFFF0000u) | l152 | (l153 << 8);
}

void FadeUpdate(inout FadeNodeState s, FadeRootStatic r, float3 c, float amount)
{
	float distance;
	const float value = FadeValue(s, r, c, distance);
	if ((s.Flags & kFadeFlagLodInUpdate) != 0)
		LodStep(s, r, distance);
	const uint type = TypeOf(s);
	if (type != 8 && LongUnseen(s) && F.SnapRadiusLimit > s.SnapRadius) {
		if (value > F.FadeInAbove || ((s.Flags & kFadeFlagFadedIn) != 0 && value > F.FadeOutBelow)) {
			s.Flags |= kFadeFlagFadedIn;
			s.CurrentFade = 1.0f;
		} else {
			s.CurrentFade = 0.0f;
			s.Flags &= ~kFadeFlagFadedIn;
		}
	}
	const bool alwaysOut = ((r.Bits >> kFadeRootBitsShift) & 1u) != 0;
	const float one = F.One;
	if (!alwaysOut) {
		const bool fadedIn = (s.Flags & kFadeFlagFadedIn) != 0;
		if (fadedIn && (!UnorderedEqual(amount, one) || !UnorderedEqual(one, s.AmountFade))) {
			precise float step = MinSS(F.DeltaTime / F.AmountTime, F.StepMax);
			precise float fade;
			if (amount > F.AmountSnapAbove) {
				fade = amount - F.AmountSnapOffset;
			} else {
				const float last = s.AmountFade;
				fade = amount >= last ? MinSS(last + step, amount) : MaxSS(last - step, amount);
			}
			s.CurrentFade = fade;
			s.AmountFade = fade;
			return;
		}
		const float current = s.CurrentFade;
		const bool fadeIn = (!fadedIn && value > F.FadeInAbove) || (current > 0.0f && current < one && value > F.FadeOutBelow);
		if (fadeIn) {
			if (Missed(s) && type != 8) {
				s.CurrentFade = 1.0f;
				s.Flags |= kFadeFlagFadedIn;
				return;
			}
			precise float fade = MinSS(MinSS(F.DeltaTime / F.FadeInTime, F.StepMax) + s.CurrentFade, one);
			s.CurrentFade = fade;
			if (fade < one)
				return;
			s.Flags |= kFadeFlagFadedIn;
			return;
		}
	}
	if (!((s.Flags & kFadeFlagFadedIn) != 0 && (alwaysOut || value < F.FadeOutBelow))) {
		const float current = s.CurrentFade;
		if (!(current > 0.0f) || !(current < one))
			return;
		if (!alwaysOut && !(value < F.FadeInAbove))
			return;
	}
	if (Missed(s) && type != 8) {
		s.CurrentFade = 0.0f;
	} else {
		precise float fade = MaxSS(s.CurrentFade - MinSS(F.DeltaTime / F.FadeOutTime, F.StepMax), 0.0f);
		s.CurrentFade = fade;
		if (fade > 0.0f)
			return;
	}
	s.Flags &= ~kFadeFlagFadedIn;
}

// Whether BSFadeNode::OnVisible goes on into the children.
bool FadeNodeOnVisible(inout FadeNodeState s, FadeRootStatic r, float3 c)
{
	const float amount = r.FadeAmount;
	if (F.FadesOn == 0)
		return true;
	if ((s.Flags & kFadeFlagSettled) != 0 && UnorderedEqual(F.One, amount) && UnorderedEqual(F.One, s.CurrentFade))
		return true;
	if (TypeOf(s) == 6 && F.Overridden == 0) {
		float distance;
		FadeValue(s, r, c, distance);
		if (F.LodUpdates == 0) {
			s.Flags |= kFadeFlagFadedIn;
			s.CurrentFade = 1.0f;
		}
		if ((s.Flags & kFadeFlagFadedIn) == 0) {
			if (Missed(s)) {
				s.CurrentFade = 1.0f;
				s.Flags |= kFadeFlagFadedIn;
			} else {
				precise float fade = MinSS(MinSS(F.DeltaTime / F.FadeInTime, F.StepMax) + s.CurrentFade, F.One);
				s.CurrentFade = fade;
				if (!(fade < F.One))
					s.Flags |= kFadeFlagFadedIn;
			}
		}
		s.LastVisible = F.Counter;
		return true;
	}
	FadeUpdate(s, r, c, amount);
	s.LastVisible = F.Counter;
	return s.CurrentFade > 0.0f && !UnorderedEqual(amount, 0.0f);
}

// For a root in view: the tree height test, then its class's OnVisible.
uint OnVisible(inout FadeNodeState s, FadeRootStatic r, float3 c)
{
	uint verdict = kFadeVerdictInView;
	const uint plan = r.Bits & kFadeRootPlanMask;
	if (plan == kFadeRootOther)
		return verdict | kFadeVerdictDrawn;
	if (plan == kFadeRootTree && c.z - F.TreeHeightBase > F.TreeHeightLimit)
		return verdict | kFadeVerdictAboveLimit;
	verdict |= kFadeVerdictServiced;
	if ((plan == kFadeRootLeaf || plan == kFadeRootTree) && F.LodUpdates != 0) {
		float distance;
		FadeValue(s, r, c, distance);
		LodStep(s, r, distance);
		s.LastVisible = F.Counter;
	}
	const bool drawn = FadeNodeOnVisible(s, r, c);
	if (plan == kFadeRootTree && (r.Bits & kFadeRootTreeLod) != 0) {
		s.Levels = (s.Levels & ~(kFadeTransitionMask << 8)) | (kFadeTransitionSettled << 8);
		s.Blend = 0.0f;
	}
	return verdict | (drawn ? kFadeVerdictDrawn : 0u);
}

#endif
