#ifndef SCENERENDERER_FADEROWS_HLSLI
#define SCENERENDERER_FADEROWS_HLSLI

// Must match Records.h.
struct FadeNodeState
{
	uint Flags;
	float CurrentFade;
	float SnapRadius;
	int LastVisible;
	float AmountFade;
	float Metric;
	float PreviousMetric;
	float Blend;
	uint Levels;
	uint Generation;
	uint Verdict;
	uint Frame;
};

struct FadeRootStatic
{
	FadeNodeState Initial;
	float Radius;
	float FadeAmount;
	float NearDistance;
	float FarDistance;
	uint Object;
	uint Bits;
	float LodScale;
	uint Generation;
};

static const uint kFadeFlagFadedIn = 1u << 14;  // Mirrors kFadeFlagFadedIn
static const uint kFadeFlagSettled = 1u << 15;  // Mirrors kFadeFlagSettled
static const uint kFadeRootSeedOdd = 1u << 23;  // Mirrors kFadeRootSeedOdd

// A root's state until FadeStateCS first updates its generation is its seed, while the seed row's generation is the root's, else the root
// row's Initial. The seed carries the engine's first OnVisible (FadeState::FirstUpdate): a node long unseen goes to 1 or 0 by its fade
// value, and a tree or plant takes one step.

// Each slot has two rows, for a generation and the next (Records.h, FadeSeedRow).
uint FadeSeedRow(uint a_root, uint a_bits) { return 2u * a_root + ((a_bits & kFadeRootSeedOdd) != 0u ? 1u : 0u); }

// No fade update has reached the row's node. The first one decides its fade from the distance, so it reads as faded out.
bool FadeUnreached(float a_fade, uint a_flags) { return a_fade >= 1.0 && (a_flags & (kFadeFlagFadedIn | kFadeFlagSettled)) == 0; }

// The seed of a root's row. False when there is none of the row's generation yet, with a_seed the row itself.
bool FadeSeedOf(StructuredBuffer<FadeRootStatic> a_seeds, uint a_root, FadeRootStatic a_row, out FadeRootStatic a_seed)
{
	a_seed = a_row;
	uint count, stride;
	a_seeds.GetDimensions(count, stride);
	const uint at = FadeSeedRow(a_root, a_row.Bits);
	if (at >= count || a_seeds[at].Generation != a_row.Generation)
		return false;
	a_seed = a_seeds[at];
	return true;
}

// The state of a root with neither an update nor a seed.
FadeNodeState FadeUnseededState(FadeRootStatic a_row)
{
	FadeNodeState state = a_row.Initial;
	if (FadeUnreached(state.CurrentFade, state.Flags))
		state.CurrentFade = 0;
	return state;
}

#endif
