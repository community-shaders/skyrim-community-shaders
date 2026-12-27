#include "RTGI/Common.hlsli"

StructuredBuffer<uint> ProbeUse : register(t0);
RWBuffer<uint> ProbeTableRW : register(u0);
RWStructuredBuffer<uint2> ProbeCellRW : register(u1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u2);
RWStructuredBuffer<float> ProbeDueRW : register(u3);   // Accumulated share of an update. One is due at 1
RWStructuredBuffer<uint> FreeProbesRW : register(u4);  // Their number, then their indices
RWStructuredBuffer<uint> TraceListRW : register(u5);
RWBuffer<uint> TraceArgumentsRW : register(u6);  // Dispatch arguments of the trace, of one group per probe, and of one group per PROBES_PER_GROUP
RWStructuredBuffer<uint> CountsRW : register(u7);

groupshared uint GroupOldest;  // Probes of older classes are released, and this share of the next younger one
groupshared float GroupReleased;
groupshared float GroupShare;

namespace RTGI
{
	static const float FULL_RATE_DISTANCE = 1120.0;  // 16 m. Beyond this, the update interval grows in proportion to the distance
	static const float LIGHTING_RATE = 0.5;          // Of probes that are not visible but light visible ones
	static const float HIDDEN_RATE = 0.25;           // Of all others, and of inactive ones on top
	static const float MOST_UPDATES = 96.0;          // Of probes that already have light, per frame
	static const uint MOST_NEW = 192;                // Probes without light traced per frame
	static const uint TRACE_GROUPS = 4;              // Per probe. Mirrors TraceProbesCS.hlsl
	static const uint PROBES_PER_GROUP = 16;         // Mirrors MoveProbesCS.hlsl

	// CountsRW holds two sets, of this frame and of the last
	static const uint RATES = 0;  // Sum of the update rates of all probes, times RATE_SCALE
	static const uint NEW = 1;    // Probes that wait for their first light
	static const uint SEEN = 2;   // For the statistics, like the next
	static const uint AGES = 4;   // Probes by how dispensable they are, see AgeClass
	static const uint AGE_CLASSES = 28;
	static const uint VISIBLE_CLASS = 0;
	static const uint LIGHTING_CLASS = 1;  // Not visible, but light visible ones
	static const uint SET = 32;
	static const float RATE_SCALE = 1024.0;

	uint Counter(uint kind, uint ago)
	{
		return ((Frame - ago) & 1) * SET + kind;
	}

	// Of a probe that nothing uses, two classes per doubling of the time since its last use
	uint AgeClass(uint age)
	{
		return min(LIGHTING_CLASS + 1 + uint(2.0 * log2(float(age + 1))), AGE_CLASSES - 1);
	}

	// Decides which classes to release so that enough probes are free, by the numbers of the last frame
	void ChooseReleased(out uint oldestKept, out float shareReleased)
	{
		uint free = FreeProbesRW[0], found = 0;
		oldestKept = AGE_CLASSES;
		shareReleased = 0.0;
		[loop] for (uint candidate = AGE_CLASSES - 1; candidate > VISIBLE_CLASS; candidate--)
		{
			// Probes that light visible ones only give way to visible ones, which take the last half of the reserve
			uint wanted = candidate == LIGHTING_CLASS ? RESERVE / 2 : RESERVE;
			if (free + found >= wanted)
				return;
			uint count = CountsRW[Counter(AGES + candidate, 1)];
			oldestKept = candidate;
			shareReleased = min(float(wanted - free - found) / float(max(count, 1)), 1.0);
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
		float rate = min(FULL_RATE_DISTANCE / max(distance(float3(coord) * Spacing, GridEye), 1.0), 1.0);
		bool seen = !(use & 1) && age <= 1;
		// Rays mark the probes that light them once per update of the probe that they belong to
		bool lights = (use & 1) && float(age) * rate * GroupShare <= 1.5;
		uint ageClass = seen ? VISIBLE_CLASS : lights ? LIGHTING_CLASS :
		                                                AgeClass(age);
		bool released = ageClass > GroupOldest || (ageClass == GroupOldest && HashFloat(probe + Hash(Frame)) < GroupReleased);
		bool inWindow = all(coord >= GridBase) && all(coord < GridBase + GRID_COUNTS), near = all(coord >= NearCorner) && all(coord < NearCorner + NEAR_COUNTS);
		// A point outside the window shares its table entry with one inside, whose probe may only be placed after this
		if (!inWindow || (!near && released)) {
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
		float due = min(ProbeDueRW[probe] + rate * GroupShare, 2.0);
		uint slot = MOST_TRACED;
		[branch] if (wanted)
		{
			uint order;
			InterlockedAdd(CountsRW[Counter(NEW, 0)], 1, order);
			if (order < MOST_NEW)
				InterlockedAdd(TraceArgumentsRW[3], 1, slot);
		}
		else if (due >= 1.0) InterlockedAdd(TraceArgumentsRW[3], 1, slot);
		// Those that do not fit into the list stay due
		[branch] if (slot < MOST_TRACED)
		{
			TraceListRW[slot] = probe;
			InterlockedAdd(TraceArgumentsRW[0], TRACE_GROUPS);
			InterlockedMax(TraceArgumentsRW[6], slot / PROBES_PER_GROUP + 1);
			due = max(due - 1.0, 0.0);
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
		RTGI::ChooseReleased(GroupOldest, GroupReleased);
		GroupShare = min(RTGI::UpdateShare, RTGI::MOST_UPDATES * RTGI::RATE_SCALE / max(float(CountsRW[RTGI::Counter(RTGI::RATES, 1)]), 1.0));
	}
	GroupMemoryBarrierWithGroupSync();
	RTGI::Schedule(probe);
}
