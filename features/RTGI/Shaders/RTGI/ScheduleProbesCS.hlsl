#include "RTGI/Common.hlsli"

StructuredBuffer<uint> ProbeUse : register(t0);
Buffer<uint> RequestCount : register(t1);  // Probes placed in this frame in [3]
RWBuffer<uint> ProbeTableRW : register(u0);
RWStructuredBuffer<uint2> ProbeCellRW : register(u1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u2);
RWStructuredBuffer<float> ProbeAgeRW : register(u3);   // Seconds since the last update
RWStructuredBuffer<uint> FreeProbesRW : register(u4);  // Their number, then their indices
RWStructuredBuffer<uint> TraceListRW : register(u5);
RWBuffer<uint> TraceArgumentsRW : register(u6);  // Dispatch arguments of the trace, of one group per probe, and of one group per PROBES_PER_GROUP
RWStructuredBuffer<uint> CountsRW : register(u7);

groupshared uint GroupClass;  // Probes that have waited longer than this class are updated, and this share of it
groupshared float GroupShare;

namespace RTGI
{
	static const float HIDDEN_RATE = 0.25;    // Of probes that the screen does not use, and of inactive ones on top
	static const uint FEW_ABOVE = 128;        // With more new probes than this in a frame, each gets fewer rays and all others wait
	static const uint GROUP = 64;             // Rays per group. Mirrors TraceProbesCS.hlsl
	static const uint PROBES_PER_GROUP = 16;  // Mirrors MoveProbesCS.hlsl

	// CountsRW holds two sets, of this frame and of the last. Mirrors RTGI::ReadStatistics
	static const uint TRACED = 0;
	static const uint WAITING = 1;  // Just moved, or their light has jumped
	static const uint SEEN = 2;
	static const uint RATES = 3;  // Sum of the update rates of all probes, times RATE_SCALE
	static const uint TILES = 4;  // Of the radiance cache, see PurgeCacheCS.hlsl
	static const uint PLACED = 5;
	static const uint WAITS = 8;  // Probes by how long they will have waited in the next frame, see WaitClass
	static const uint WAIT_CLASSES = 56;
	static const uint SET = 64;
	static const float RATE_SCALE = 1024.0;

	uint Counter(uint kind, uint ago)
	{
		return ((Frame - ago) & 1) * SET + kind;
	}

	// Eight classes per doubling of the wait
	uint WaitClass(float seconds)
	{
		static const float SHORTEST = 0.0625;
		return uint(clamp(8.0 * log2(max(seconds, SHORTEST) / SHORTEST), 0.0, float(WAIT_CLASSES - 2)));
	}

	bool FewRays()
	{
		return RequestCount[3] > FEW_ABOVE;
	}

	// Finds how long a probe must have waited for an update, so that as many are due as the budget allows, from the counts
	// of the last frame
	void ChooseClass(out uint chosen, out float share)
	{
		// New probes come on top, but half of the budget remains for the others
		float budget = max(UpdateBudget - float(RequestCount[3]), 0.5 * UpdateBudget), found = 0.0;
		// A sudden change of all light may take more
		if (CountsRW[Counter(WAITS + WAIT_CLASSES - 1, 1)] > uint(UpdateBudget))
			budget *= 2.0;
		chosen = 0;
		share = 1.0;
		[loop] for (uint candidate = WAIT_CLASSES; candidate-- > 0;)
		{
			float count = float(CountsRW[Counter(WAITS + candidate, 1)]);
			if (found + count >= budget) {
				chosen = candidate;
				share = (budget - found) / count;
				return;
			}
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
		bool seen = Frame - ProbeUse[probe] <= Frame - OldestProbeUse;
		bool inWindow = all(coord >= GridBase) && all(coord < GridBase + GRID_COUNTS), near = all(coord >= NearCorner) && all(coord < NearCorner + NEAR_COUNTS);
		// A point outside the window shares its table entry with one inside, whose probe may only be placed after this
		if (!inWindow || !(seen || near)) {
			uint3 counts = uint3(GRID_COUNTS), place = uint3(coord + 256 * GRID_COUNTS) % counts;
			Release(probe, place.x + counts.x * (place.y + counts.y * place.z));
			return;
		}

		uint info = ProbeInfoRW[probe];
		if (Restart == 1)
			info &= ~(PROBE_UPDATES << PROBE_UPDATES_SHIFT | PROBE_MOVES << PROBE_MOVES_SHIFT);
		if (Restart)
			info |= PROBE_RELIT;
		// Arms and held items read the probes around the camera but do not mark them
		float rate = min(FullRateDistance / max(distance(float3(coord) * Spacing, GridEye), 1.0), 1.0);
		if (!seen && any(abs(float3(coord) * Spacing - GridEye) > 2.0 * Spacing))
			rate *= HIDDEN_RATE;
		if (info & PROBE_INACTIVE)
			rate *= HIDDEN_RATE;
		float seconds = ProbeAgeRW[probe] + FrameTime;
		ProbeAgeRW[probe] = seconds;

		// New probes are traced at once. Those that were moved or whose light has jumped have light already and go first among
		// the others, which take turns: the one that has waited longest for its distance comes next
		bool placed = !(info & PROBE_TRACED), few = FewRays();
		bool wanted = !(info >> PROBE_UPDATES_SHIFT & PROBE_UPDATES) || (info & PROBE_RELIT);
		uint waited = wanted ? WAIT_CLASSES - 1 : WaitClass(seconds * rate), slot = MOST_RAYS;
		bool due = placed || (!few && (waited > GroupClass || (waited == GroupClass && HashFloat(probe + Hash(Frame)) < GroupShare)));
		uint capacity = MOST_RAYS / (few ? FEW_RAYS : RAYS_PER_PROBE);
		[branch] if (due)
			InterlockedAdd(TraceArgumentsRW[3], 1, slot);
		// Those that do not fit into the list stay due
		[branch] if (slot < capacity)
		{
			TraceListRW[slot] = probe | (few ? LISTED_FEW : 0);
			InterlockedAdd(TraceArgumentsRW[0], (few ? FEW_RAYS : RAYS_PER_PROBE) / GROUP);
			InterlockedMax(TraceArgumentsRW[6], slot / PROBES_PER_GROUP + 1);
			InterlockedAdd(CountsRW[Counter(TRACED, 0)], 1);
			// A few rays only give a first impression, which the next update replaces
			if (few)
				info |= PROBE_ROUGH;
			seconds = 0.0;
			wanted = few;
		}
		InterlockedAdd(CountsRW[Counter(WAITS + (wanted ? WAIT_CLASSES - 1 : WaitClass((seconds + FrameTime) * rate)), 0)], 1);
		InterlockedAdd(CountsRW[Counter(PLACED, 0)], placed ? 1 : 0);
		ProbeInfoRW[probe] = info;
		InterlockedAdd(CountsRW[Counter(WAITING, 0)], wanted ? 1 : 0);
		InterlockedAdd(CountsRW[Counter(SEEN, 0)], seen ? 1 : 0);
		InterlockedAdd(CountsRW[Counter(RATES, 0)], uint(rate * RATE_SCALE));
	}
}

// Releases probes that left the window or are not needed anymore, and selects the ones to trace: all new ones, and as many of
// the others as the budget allows
[numthreads(64, 1, 1)] void main(uint probe : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	if (thread == 0)
		RTGI::ChooseClass(GroupClass, GroupShare);
	GroupMemoryBarrierWithGroupSync();
	RTGI::Schedule(probe);
}
