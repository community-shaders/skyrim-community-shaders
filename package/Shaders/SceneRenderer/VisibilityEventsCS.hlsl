// The main camera's visibility as change events.
//
// The engine's cull leaves kAccumulated, NiAVObject flag bit 26, on roots and geometries it found in view. Animation updates, dynamic
// light receivers and the tree clock read it, so it must still be written where the engine's culls do not run.
// A fade root's verdict is FadeStateCS's kFadeVerdictInView, a geometry's is depth phase 1's frustum stamp. HZB occlusion is no part
// of it, since the engine's cull does not make that test.
// This pass appends what changed since it last reported per slot, and the host reads the list back.
// A root's word is keyed by its listing's generation. An object slot has none, so the host resolves its occupant with the tables of the
// event's frame. Both words carry the reset epoch they were reported in, which the host raises when its decoder starts again (a new
// world, grown words), and a word of an earlier epoch counts as never reported.

#include "SceneRenderer/BuildDrawsLayout.hlsli"
#include "SceneRenderer/FadeRoots.hlsli"

// Must match VisibilityEventsConstants in GpuLayouts.h.
cbuffer VisibilityEventsConstants : register(b0)
{
	uint RootsIndex;           // StructuredBuffer<FadeRootStatic>, the listings' generations
	uint StatesIndex;          // StructuredBuffer<FadeNodeState>, FadeStateCS's rows after this frame's update
	uint FrameIndex;           // StructuredBuffer<FadeFrame>, one row
	uint FrustumIndex;         // ByteAddressBuffer, per object depth phase 1's frustum stamp
	uint RootReportedIndex;    // RWStructuredBuffer<uint4>, per root the generation, bits and reset epoch (w) last reported
	uint ObjectReportedIndex;  // RWStructuredBuffer<uint>, per object the reset epoch and bits last reported
	uint EventsIndex;          // RWStructuredBuffer<uint>, the header then the events
	uint EventCapacity;        // the events the list and every readback slot hold
	uint RootSlots;            // root threads, followed by the object threads
	uint ObjectSlots;          // object threads, the scene's object capacity
}

static const uint kNoObject = 0xFFFFFFFFu;  // Mirrors Fades::kNoObject
// The stamp in the low 28 bits, the fade drop in bit 31.
// A header: the appended count, which may pass capacity, the run's stamp, and the reset epoch, which the host writes. Then four words
// per event.
static const uint kHeaderWords = 4;          // Mirrors kVisibilityEventHeaderWords
static const uint kKindRoot = 0;             // Mirrors kVisibilityKindRoot
static const uint kKindObject = 1;           // Mirrors kVisibilityKindObject
static const uint kBitVisible = 1u << 0;     // Mirrors kVisibilityBitVisible. Root InView, or an object stamped and not fade-hidden
static const uint kBitVerdict = 1u << 2;     // Mirrors kVisibilityBitVerdict. FadeStateCS updated the root's listing this frame
static const uint kBitFadeHidden = 1u << 3;  // Mirrors kVisibilityBitFadeHidden. An object stamped in view but dropped by its root's fade
// An object's reported word: the bits, and the reset epoch above them.
static const uint kReportedEpochShift = 4;
static const uint kReportedBits = (1u << kReportedEpochShift) - 1u;

static uint SceneFrame;
static uint ResetEpoch;

// False when it does not fit: the caller keeps its word, so it is appended next frame.
bool Append(uint a_slot, uint a_generation, uint a_kind, uint a_bits)
{
	RWStructuredBuffer<uint> events = ResourceDescriptorHeap[EventsIndex];
	uint at;
	InterlockedAdd(events[0], 1u, at);
	if (at >= EventCapacity)
		return false;
	const uint word = kHeaderWords + at * 4u;
	events[word] = a_slot;
	events[word + 1u] = a_generation;
	events[word + 2u] = a_kind;
	events[word + 3u] = a_bits;
	return true;
}

void RootSlot(uint a_slot, FadeFrame a_frame)
{
	if (a_slot >= a_frame.RootCount)
		return;
	StructuredBuffer<FadeRootStatic> roots = ResourceDescriptorHeap[RootsIndex];
	const FadeRootStatic root = roots[a_slot];
	if (min(root.Object ^ kNoObject, root.Generation) == 0u)
		return;
	RWStructuredBuffer<uint4> reported = ResourceDescriptorHeap[RootReportedIndex];
	uint4 last = reported[a_slot];
	const uint lastBits = (last.x == root.Generation && last.w == ResetEpoch) ? last.y : 0u;
	last.y = lastBits;
	// Without a camera this frame FadeStateCS updated nothing, so the words stand.
	if (a_frame.LodAdjust != 0.0f) {
		StructuredBuffer<FadeNodeState> states = ResourceDescriptorHeap[StatesIndex];
		const FadeNodeState state = states[a_slot];
		const bool updated = state.Generation == root.Generation && state.Frame == SceneFrame;
		const uint bits = updated ? (kBitVerdict | ((state.Verdict & kFadeVerdictInView) != 0 ? kBitVisible : 0u)) : 0u;
		if (lastBits != bits && Append(a_slot, root.Generation, kKindRoot, bits))
			last.y = bits;
	}
	last.x = root.Generation;
	last.w = ResetEpoch;
	reported[a_slot] = last;
}

void ObjectSlot(uint a_slot)
{
	ByteAddressBuffer frustum = ResourceDescriptorHeap[FrustumIndex];
	RWStructuredBuffer<uint> reported = ResourceDescriptorHeap[ObjectReportedIndex];
	uint reportedSlots, stride;
	reported.GetDimensions(reportedSlots, stride);
	// ObjectSlots bounds the stamps. A raw GetDimensions would read a structured view's element count on D3D12.
	if (a_slot >= reportedSlots)
		return;
	const uint stamp = frustum.Load(a_slot * 4u);
	const bool stamped = (stamp & kFrustumStampMask) == (SceneFrame & kFrustumStampMask);
	const uint bits = stamped ? ((stamp & kFrustumFadeHidden) == 0 ? kBitVisible : kBitFadeHidden) : 0u;
	const uint last = reported[a_slot];
	// Never reported: out of view as far as the host knows.
	const uint lastBits = (last >> kReportedEpochShift) == ResetEpoch ? (last & kReportedBits) : 0u;
	const uint word = (ResetEpoch << kReportedEpochShift) | bits;
	if (lastBits == bits) {
		reported[a_slot] = word;
		return;
	}
	if (Append(a_slot, 0u, kKindObject, bits))
		reported[a_slot] = word;
}

[numthreads(64, 1, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	StructuredBuffer<FadeFrame> frames = ResourceDescriptorHeap[FrameIndex];
	const FadeFrame frame = frames[0];
	SceneFrame = frame.SceneFrame;
	RWStructuredBuffer<uint> events = ResourceDescriptorHeap[EventsIndex];
	ResetEpoch = events[2];
	const uint index = dispatchID.x;
	if (index < RootSlots)
		RootSlot(index, frame);
	else if (index - RootSlots < ObjectSlots)
		ObjectSlot(index - RootSlots);
}
