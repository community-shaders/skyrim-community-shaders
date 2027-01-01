// The fade and LOD state that BSFadeNode::OnVisible keeps, for every fade root a DCLF member draws under: one thread per root slot.
// It runs a frame ahead on the compute queue and publishes into one of two outputs by the render's parity. The builds read the other
// one, so nothing waits for this pass.

#include "Common/LinearDispatch.hlsli"
#include "DrawcallLimitFix/Features/Fades/FadeUpdate.hlsli"
#include "DrawcallLimitFix/PortalPrograms.hlsli"
#include "DrawcallLimitFix/PortalQueries.hlsli"
#include "SceneRenderer/BuildDrawsLatch.hlsli"
#include "SceneRenderer/FadeRoots.hlsli"

// Must match FadeStateConstants (Features/Fades/FadeLayout.h).
cbuffer FadeStateConstants : register(b0)
{
	uint RootsIndex;   // StructuredBuffer<FadeRootStatic>
	uint StatesIndex;  // RWStructuredBuffer<FadeNodeState>
	uint FrameIndex;   // StructuredBuffer<FadeFrame>, one row
	uint LatchIndex;   // ByteAddressBuffer, the depth segment's BuildDrawsLatch
	uint LatchOffset;
	uint OutIndex0;          // RWStructuredBuffer<FadeNodeState>, published states of even frames
	uint OutIndex1;          // and of the odd
	uint RootProgramsIndex;  // StructuredBuffer<uint>, each root's program, or kPortalNoProgram for frustum only
	uint AnimatedIndex;      // StructuredBuffer<uint>, per root the scene frame whose animation batch updated it
	uint EventsIndex;        // RWStructuredBuffer<uint>, the write-back's events after a count word
	uint ReportedIndex;      // RWStructuredBuffer<uint2>, per root the generation and milestone last reported
	uint EventCapacity;      // the events the list holds
	uint PortalQueriesIndex;
	uint PortalResultsIndex;
}

static const uint kNoObject = 0xFFFFFFFFu;       // Mirrors Fades::kNoObject
static const uint kFadeRootMapHiddenShift = 18;  // Mirrors kFadeRootMapHiddenShift
static const uint kFadeEventHeaderWords = 4;     // Mirrors kFadeEventHeaderWords
static const uint kFadeEventWords = 8;           // Mirrors kFadeEventWords

// The main camera's cull test for the root, as Process1 (AE 76553) makes it before OnVisible, through DCLF's portal programs.
static const uint kFadeRootAlwaysDraw = 1u << 20;        // Mirrors kFadeRootAlwaysDraw
static const uint kFadeRootPreprocessed = 1u << 21;      // Mirrors kFadeRootPreprocessed
static const uint kFadeRootPreprocessHidden = 1u << 22;  // Mirrors kFadeRootPreprocessHidden
// A LOD type stored after the seed was read. It replaces the state's.
static const uint kFadeRootTypeShift = 24;                                                                                                                         // Mirrors kFadeRootTypeShift
static const uint kFadeRootTyped = 1u << 28;                                                                                                                       // Mirrors kFadeRootTyped
static const uint kFadeRootNodeBits = kFadeRootPlanMask | (0xFFu << kFadeRootBitsShift) | kFadeRootTreeThresholds | kFadeRootAlwaysDraw | kFadeRootPreprocessed |  // Mirrors kFadeRootNodeBits
                                      kFadeRootPreprocessHidden;

// As Records.h's MergeFadeSeed. False when there is no seed of the row's generation yet.
bool MergeSeed(uint a_slot, inout FadeRootStatic a_root)
{
	const uint seedsIndex = BuildDrawsLatchAt(LatchIndex, LatchOffset).fadeSeedsIndex;
	if (seedsIndex == 0)
		return false;
	StructuredBuffer<FadeRootStatic> seeds = ResourceDescriptorHeap[seedsIndex];
	FadeRootStatic seed;
	if (!FadeSeedOf(seeds, a_slot, a_root, seed))
		return false;
	seed.Object = a_root.Object;
	seed.FadeAmount = a_root.FadeAmount;
	seed.Bits = (seed.Bits & kFadeRootNodeBits) | (a_root.Bits & ~kFadeRootNodeBits);
	a_root = seed;
	return true;
}

// Must match Records.h's FadeRootBound. The root node's world bound, sampled this frame.
struct FadeRootBound
{
	float3 Centre;
	float Radius;
	uint Generation;
	uint3 Pad;
};

// The root node's own bound, as BSFadeNode::OnVisible tests it. False until a bound of the root's generation is sampled.
bool RootBound(uint a_slot, uint a_generation, out float4 a_bound)
{
	a_bound = float4(0.0f, 0.0f, 0.0f, 0.0f);
	const uint boundsIndex = BuildDrawsLatchAt(LatchIndex, LatchOffset).fadeRootBoundsIndex;
	if (boundsIndex == 0)
		return false;
	StructuredBuffer<FadeRootBound> bounds = ResourceDescriptorHeap[boundsIndex];
	uint count, stride;
	bounds.GetDimensions(count, stride);
	if (a_slot >= count)
		return false;
	const FadeRootBound bound = bounds[a_slot];
	a_bound = float4(bound.Centre, bound.Radius);
	return bound.Generation == a_generation;
}

// The cull test without a program. The engine passes a preprocessed actor root by its flags, but the seed's are stale, so it is tested here.
bool FrustumInView(float3 a_centre, float a_radius, uint a_rootBits)
{
	return (a_rootBits & kFadeRootAlwaysDraw) != 0u || LatchInView(BuildDrawsLatchAt(LatchIndex, LatchOffset), a_centre, a_radius);
}

// What the write-back is told of, since the engine reads the root's node: 0 faded out, 1 fading, 2 faded in, plus the LOD level and
// transition.
uint FadeMilestone(FadeNodeState a_state)
{
	const uint fade = a_state.CurrentFade <= 0.0 ? 0u : (a_state.CurrentFade >= 1.0 ? 2u : 1u);
	return fade | ((a_state.Levels & 0xFu) << 2) | (((a_state.Levels >> 12) & 0x7u) << 6);
}

// Appends an event when the milestone changed. One that does not fit is tried again next frame.
void ReportMilestone(uint a_index, FadeRootStatic a_root, FadeNodeState a_state)
{
	// One compare, because AMD's RDNA2 compiler drops every event past an exit on an || of equalities (docs/development/shader-rules.md).
	if (min(EventsIndex, ReportedIndex) == 0u)
		return;
	RWStructuredBuffer<uint2> reported = ResourceDescriptorHeap[ReportedIndex];
	uint2 last = reported[a_index];
	// A new listing always writes its first update. The engine may still step the node after the seed was copied from it.
	if (last.x != a_root.Generation)
		last = uint2(a_root.Generation, 0xFFFFFFFFu);
	const uint milestone = FadeMilestone(a_state);
	const bool report = last.y != milestone;
	uint2 next = uint2(a_root.Generation, milestone);
	if (report) {
		RWStructuredBuffer<uint> events = ResourceDescriptorHeap[EventsIndex];
		uint slot;
		InterlockedAdd(events[0], 1u, slot);
		if (slot < EventCapacity) {
			const uint at = kFadeEventHeaderWords + slot * kFadeEventWords;
			events[at] = a_index;
			events[at + 1u] = a_root.Generation;
			events[at + 2u] = a_state.Flags;
			events[at + 3u] = asuint(a_state.CurrentFade);
			events[at + 4u] = a_state.Levels;
			events[at + 5u] = asuint(a_state.Blend);
			events[at + 6u] = asuint(a_state.AmountFade);
		} else {
			next = last;
		}
	}
	reported[a_index] = next;
}

[numthreads(64, 1, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const uint index = LinearThread(dispatchID.xy, 64);
	StructuredBuffer<FadeFrame> frames = ResourceDescriptorHeap[FrameIndex];
	F = frames[0];
	if (index >= F.RootCount)
		return;
	StructuredBuffer<FadeRootStatic> roots = ResourceDescriptorHeap[RootsIndex];
	RWStructuredBuffer<FadeNodeState> states = ResourceDescriptorHeap[StatesIndex];
	FadeRootStatic root = roots[index];
	RWStructuredBuffer<FadeNodeState> published = ResourceDescriptorHeap[F.OutSlot != 0 ? OutIndex1 : OutIndex0];
	FadeNodeState state = states[index];
	// A growth's step states are undefined and may hold any generation, so the state carries over from the last published ones.
	if (min(F.CarryIndex, root.Generation) != 0u) {
		StructuredBuffer<FadeNodeState> carry = ResourceDescriptorHeap[F.CarryIndex];
		uint count, stride;
		carry.GetDimensions(count, stride);
		state = (FadeNodeState)0;
		if (index < count && carry[index].Generation == root.Generation)
			state = carry[index];
		states[index] = state;
	}
	// No root, or its seed is not sampled yet.
	if (min(root.Object ^ kNoObject, root.Generation) == 0u || !MergeSeed(index, root)) {
		published[index] = state;
		return;
	}
	if (state.Generation != root.Generation) {
		state = root.Initial;
		state.Generation = root.Generation;
		state.Verdict = 0;
		state.Frame = 0;
	}
	if ((root.Bits & kFadeRootTyped) != 0u)
		state.Levels = (state.Levels & ~0xF00u) | (((root.Bits >> kFadeRootTypeShift) & 0xFu) << 8);
	// Once a frame, and only with a camera. abs clears the sign, so that -0 counts as no camera.
	if (min(state.Frame ^ F.SceneFrame, asuint(abs(F.LodAdjust))) == 0u) {
		published[index] = state;
		return;
	}
	float4 bound;
	if (!RootBound(index, root.Generation, bound)) {
		published[index] = state;
		return;
	}
	const float3 centre = bound.xyz;
	state.Verdict = 0;
	// The animation job's updates since the last cull, for a reference its cull did not reach. The word holds their number in its low 4
	// bits, then the low 28 bits of the scene frame.
	uint updates = 0;
	if (AnimatedIndex != 0) {
		StructuredBuffer<uint> stamps = ResourceDescriptorHeap[AnimatedIndex];
		const uint word = stamps[index];
		if ((word >> 4) == (F.SceneFrame & 0x0FFFFFFFu))
			updates = word & 0xFu;
	}
	const bool animated = updates != 0;
	if (animated) {
		const FadeFrame frame = F;
		F.Eye = F.AnimEye;
		F.LodAdjust = F.AnimLodAdjust;
		F.Counter = F.AnimCounter;
		F.DeltaTime = F.AnimDeltaTime;
		F.StepMax = F.AnimStepMax;
		for (uint u = 0; u < updates; ++u)
			FadeUpdate(state, root, centre, root.FadeAmount);
		F = frame;
	}
	StructuredBuffer<uint2> portalResults = ResourceDescriptorHeap[PortalResultsIndex];
	const uint2 portalResult = portalResults[index];
	if (portalResult.x == F.SceneFrame && portalResult.y == 1u)
		state.Verdict = OnVisible(state, root, centre);
	if (animated)
		state.Verdict |= kFadeVerdictAnimated | (updates << 5);
	state.Frame = F.SceneFrame;
	states[index] = state;
	published[index] = state;
	ReportMilestone(index, root, state);
}

	[numthreads(64, 1, 1)] void PreparePortalQueries(uint3 id : SV_DispatchThreadID)
{
	RWStructuredBuffer<PortalQuery> queries = ResourceDescriptorHeap[PortalQueriesIndex];
	uint capacity, stride;
	queries.GetDimensions(capacity, stride);
	const uint slot = LinearThread(id.xy, 64);
	if (slot >= capacity)
		return;
	StructuredBuffer<FadeFrame> frames = ResourceDescriptorHeap[FrameIndex];
	F = frames[0];
	PortalQuery query = (PortalQuery)0;
	query.Destination = slot;
	query.Generation = F.SceneFrame;
	query.Flags = kPortalQueryJudged;  // rejected unless a live, seeded root fills this slot
	if (slot < F.RootCount) {
		StructuredBuffer<FadeRootStatic> roots = ResourceDescriptorHeap[RootsIndex];
		FadeRootStatic root = roots[slot];
		float4 bound;
		// One the world map hides stays rejected: the main view doesn't visit it, and its fade stands still.
		const uint shown = 1u - ((root.Bits >> kFadeRootMapHiddenShift) & F.MapHides);
		if (min(root.Object ^ kNoObject, root.Generation) * shown != 0u && MergeSeed(slot, root) &&
			RootBound(slot, root.Generation, bound)) {
			const BuildDrawsLatch latch = BuildDrawsLatchAt(LatchIndex, LatchOffset);
			query.Bound = bound;
			uint program = kPortalNoProgram;
			if (RootProgramsIndex != 0) {
				StructuredBuffer<uint> programs = ResourceDescriptorHeap[RootProgramsIndex];
				program = programs[slot];
			}
			uint programCount = 0;
			// The frame's published programs, 0 for frustum only.
			const uint programsIndex = latch.portalProgramsIndex;
			if (programsIndex != 0) {
				ByteAddressBuffer programs = ResourceDescriptorHeap[programsIndex];
				programCount = programs.Load(kPortalSetBytes);
			}
			if (program >= programCount || (root.Bits & kFadeRootPreprocessed) != 0u) {
				query.Program = FrustumInView(query.Bound.xyz, query.Bound.w, root.Bits) ? 1u : 0u;
			} else {
				query.Bound.w = PortalRadiusWithMargin(query.Bound.w, latch.cullEye.w);
				query.Program = program;
				query.Flags = ((root.Bits & kFadeRootAlwaysDraw) != 0u ? kPortalNodeAlwaysDraw : 0u) | ((root.Bits & kFadeRootPreprocessed) != 0u ? kPortalNodePreprocessed : 0u) | ((root.Bits & kFadeRootPreprocessHidden) != 0u ? kPortalNodeNotVisible : 0u);
			}
		}
	}
	queries[slot] = query;
}
