#include "RTGI/Common.hlsli"

StructuredBuffer<uint> ProbeUse : register(t0);
RWBuffer<uint> ProbeTableRW : register(u0);
RWStructuredBuffer<uint2> ProbeCellRW : register(u1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u2);
RWStructuredBuffer<float3> ProbeDueRW : register(u3);  // Accumulated share of an update, which is due at 1, the seconds since the last, and the share since the last use
RWStructuredBuffer<uint> FreeProbesRW : register(u4);  // Their number, then their indices
RWStructuredBuffer<uint> TraceListRW : register(u5);
RWBuffer<uint> TraceArgumentsRW : register(u6);  // Dispatch arguments of the trace, of one group per probe, and of one group per PROBES_PER_GROUP
RWStructuredBuffer<uint> CountsRW : register(u7);

groupshared uint GroupMissing;  // Probes to release in this frame
groupshared uint GroupOldest;   // They come from the classes older than this one, and this share of it
groupshared float GroupReleased;
groupshared float GroupShare;  // Of an update that a probe with a rate of 1 is due in this frame

namespace RTGI
{
	static const float LIGHTING_RATE = 0.5;  // Of probes that are not visible but light visible ones
	static const float HIDDEN_RATE = 0.25;   // Of all others, and of inactive ones on top
	// The most probes traced per second and per frame. Slow frames do not get slower by tracing more
	static const float UPDATES_PER_SECOND = 2880.0, MOST_UPDATES = 96.0;  // Regular updates, on average
	static const float NEW_PER_SECOND = 5760.0, MOST_NEW = 192.0;         // Of probes just placed or moved, and after a jump of the light
	static const float REPLACED_PER_SECOND = 480.0;                       // Probes released to make room for those that rays request
	static const uint TRACE_GROUPS = 4;                                   // Per probe. Mirrors TraceProbesCS.hlsl
	static const uint PROBES_PER_GROUP = 16;                              // Mirrors MoveProbesCS.hlsl

	// CountsRW holds two sets, of this frame and of the last
	static const uint RATES = 0;     // Sum of the update rates of all probes, times RATE_SCALE
	static const uint NEW = 1;       // Probes to trace as soon as possible: just placed, moved or woken, and all after a restart
	static const uint SEEN = 2;      // For the statistics
	static const uint MISSING = 3;   // Probes to release
	static const uint RELEASED = 4;  // Probes chosen for it
	static const uint AGES = 5;      // Probes by the time since their last use, see AgeClass
	static const uint AGE_CLASSES = 27;
	static const uint VISIBLE_CLASS = 0;
	static const uint SET = 32;
	static const float RATE_SCALE = 1024.0;

	uint Counter(uint kind, uint ago)
	{
		return ((Frame - ago) & 1) * SET + kind;
	}

	// Of a probe that is not visible, two classes per doubling of the time since its last use. The time counts in updates, as
	// distant probes are also used less often: the probes around them update more slowly
	uint AgeClass(float updates)
	{
		return min(VISIBLE_CLASS + 1 + uint(2.0 * log2(8.0 * updates + 1.0)), AGE_CLASSES - 1);
	}

	// Decides how many probes to release and which classes they come from, by the numbers of the last frame. Below half of the
	// reserve all that is missing is released at once, for the screen. The other half refills slowly, and rays may use its upper
	// part, see PlaceProbesCS.hlsl. In wide views rays reach more grid points than the pool has probes, so with a faster refill
	// probes would come and go before they have any light and use up the rays of all others
	void ChooseReleased(out uint missing, out uint oldestKept, out float shareReleased)
	{
		// Other groups may have released some already, so the first group decides, which sees the fewest
		int free = FreeProbesRW[0];
		uint wanted = free < int(RESERVE) ? uint(max(float(int(RESERVE / 2) - free), REPLACED_PER_SECOND * FrameTime + 0.5)) : 0;
		InterlockedMax(CountsRW[Counter(MISSING, 0)], wanted, missing);
		missing = max(missing, wanted);
		float found = 0.0;
		oldestKept = AGE_CLASSES;
		shareReleased = 0.0;
		[loop] for (uint candidate = AGE_CLASSES - 1; candidate > VISIBLE_CLASS; candidate--)
		{
			if (found >= float(missing))
				return;
			float count = float(CountsRW[Counter(AGES + candidate, 1)]);
			oldestKept = candidate;
			shareReleased = min((float(missing) - found) / max(count, 1.0), 1.0);
			found += count;
		}
	}

	void Release(uint probe, uint place)
	{
		uint before;
		ProbeTableRW[place] = 0;
		ProbeCellRW[probe] = 0;
		ProbeInfoRW[probe] = 0;
		InterlockedAdd(FreeProbesRW[0], 1, before);
		FreeProbesRW[before + 1] = probe;
	}

	void Schedule(uint probe)
	{
		uint2 cell = ProbeCellRW[probe];
		if (!(cell.y & CELL_HELD))
			return;
		int3 coord = UnpackCell(cell);
		uint use = ProbeUse[probe], age = Frame - (use >> 1);
		float rate = min(FullRateDistance / max(distance(float3(coord) * Spacing, GridEye), 1.0), 1.0);
		bool seen = !(use & 1) && age <= 1;
		// Rays mark the probes that light them once per update of the probe that they belong to
		float3 due = ProbeDueRW[probe];
		due.z = (age <= 1 ? 0.0 : due.z) + rate * GroupShare;
		bool lights = (use & 1) && due.z <= 1.5;
		uint ageClass = seen ? VISIBLE_CLASS : AgeClass(due.z);
		bool inWindow = all(coord >= GridBase) && all(coord < GridBase + GRID_COUNTS), near = all(coord >= NearCorner) && all(coord < NearCorner + NEAR_COUNTS);
		bool released = !near && (ageClass > GroupOldest || (ageClass == GroupOldest && HashFloat(probe + Hash(Frame)) < GroupReleased));
		// Some have grown older than any that the last frame has counted, so there can be more than needed
		[branch] if (released && inWindow)
		{
			uint order;
			InterlockedAdd(CountsRW[Counter(RELEASED, 0)], 1, order);
			released = order < GroupMissing;
		}
		// A point outside the window shares its table entry with one inside, whose probe may only be placed after this
		if (!inWindow || released) {
			uint3 counts = uint3(GRID_COUNTS), place = uint3(coord + 256 * GRID_COUNTS) % counts;
			Release(probe, place.x + counts.x * (place.y + counts.y * place.z));
			return;
		}
		if (!near)
			InterlockedAdd(CountsRW[Counter(AGES + ageClass, 0)], 1);

		// Arms and held items read the probes around the camera but do not mark them
		if (!seen && any(abs(float3(coord) * Spacing - GridEye) > 2.0 * Spacing))
			rate *= lights ? LIGHTING_RATE : HIDDEN_RATE;

		uint info = ProbeInfoRW[probe];
		if (info & PROBE_INACTIVE)
			rate *= HIDDEN_RATE;
		if (Restart == 1)
			info &= ~(PROBE_UPDATES << PROBE_UPDATES_SHIFT | PROBE_MOVES << PROBE_MOVES_SHIFT);
		if (Restart == 2)
			info |= PROBE_RELIT;
		// Probes that were just placed or moved, and all after a sudden change of the light, are traced as soon as possible
		bool wanted = !(info >> PROBE_UPDATES_SHIFT & PROBE_UPDATES) || (info & PROBE_RELIT);
		due.x = min(due.x + (wanted ? 0.0 : rate * GroupShare), 2.0);
		due.y += FrameTime;
		uint slot = MOST_TRACED;
		[branch] if (wanted)
		{
			uint order;
			InterlockedAdd(CountsRW[Counter(NEW, 0)], 1, order);
			if (float(order) < min(NEW_PER_SECOND * FrameTime, MOST_NEW))
				InterlockedAdd(TraceArgumentsRW[3], 1, slot);
		}
		else if (due.x >= 1.0) InterlockedAdd(TraceArgumentsRW[3], 1, slot);
		// Those that do not fit into the list stay due
		[branch] if (slot < MOST_TRACED)
		{
			TraceListRW[slot] = probe;
			InterlockedAdd(TraceArgumentsRW[0], TRACE_GROUPS);
			InterlockedMax(TraceArgumentsRW[6], slot / PROBES_PER_GROUP + 1);
			// Probes placed together start with different shares, which their first trace leaves as they are
			if (!wanted)
				due.x -= 1.0;
		}
		ProbeDueRW[probe] = due;
		InterlockedAdd(CountsRW[Counter(RATES, 0)], uint(rate * RATE_SCALE));
		InterlockedAdd(CountsRW[Counter(SEEN, 0)], seen ? 1 : 0);

		if (info & PROBE_TRACED) {
			uint faded = min((info >> PROBE_FADE_SHIFT & PROBE_FADE) + FadeStep, PROBE_FADE);
			info = info & ~(PROBE_FADE << PROBE_FADE_SHIFT) | faded << PROBE_FADE_SHIFT;
		}
		ProbeInfoRW[probe] = info;
	}
}

// Releases probes that left the window or are not needed anymore, and selects the ones to trace. Their number per frame is
// limited by lowering the rates of all, so slow frames and large scenes take longer per update instead of costing more
[numthreads(64, 1, 1)] void main(uint probe : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	if (thread == 0) {
		RTGI::ChooseReleased(GroupMissing, GroupOldest, GroupReleased);
		GroupShare = min(RTGI::UpdateShare, min(RTGI::UPDATES_PER_SECOND * RTGI::FrameTime, RTGI::MOST_UPDATES) * RTGI::RATE_SCALE / max(float(CountsRW[RTGI::Counter(RTGI::RATES, 1)]), 1.0));
	}
	GroupMemoryBarrierWithGroupSync();
	RTGI::Schedule(probe);
}
