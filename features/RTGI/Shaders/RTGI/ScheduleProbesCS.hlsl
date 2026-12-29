#include "RTGI/Common.hlsli"

StructuredBuffer<uint> ProbeUse : register(t0);
RWBuffer<uint> ProbeTableRW : register(u0);
RWStructuredBuffer<uint2> ProbeCellRW : register(u1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u2);
RWStructuredBuffer<float> ProbeAgeRW : register(u3);   // Seconds since the last update
RWStructuredBuffer<uint> FreeProbesRW : register(u4);  // Their number, then their indices
RWStructuredBuffer<uint> TraceListRW : register(u5);
RWBuffer<uint> TraceArgumentsRW : register(u6);  // Dispatch arguments of the trace, and of one group per probe
RWStructuredBuffer<uint> CountsRW : register(u7);

groupshared uint GroupClass;  // Probes that have waited longer than this class are updated, and this share of it
groupshared float GroupShare;

namespace RTGI
{
	static const float HIDDEN_RATE = 0.25;  // Of probes that the screen does not use, and of inactive ones on top
	static const uint FEW_ABOVE = 128;      // With more new probes than this in a frame, each gets fewer rays and all others wait
	static const uint GROUP = 64;           // Rays per group. Mirrors TraceProbesCS.hlsl

	// CountsRW holds two sets, of this frame and of the last. Mirrors RTGI::ReadStatistics
	static const uint TRACED = 0;
	static const uint WAITING = 1;  // Just moved, or their light has jumped
	static const uint SEEN = 2;
	static const uint RATES = 3;   // Sum of the update rates of all probes, times RATE_SCALE
	static const uint TILES = 4;   // Of the radiance cache, see PurgeCacheCS.hlsl
	static const uint PLACED = 5;  // New probes, counted by PlaceProbesCS.hlsl
	static const uint DUE = 6;     // Probes that wanted an update in their turn
	static const uint WAITS = 8;   // Probes by their turn, see TurnClass
	static const uint WAIT_CLASSES = 56;
	static const uint FIRST_UPDATES = 4;  // Of a new probe, which are averaged. See History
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

	// The class of a probe, of which the highest comes first. Probes with fewer than FIRST_UPDATES updates count as if they had
	// waited for long: the light of a single one is noisy, and if the others took their regular turns, about a second apart, a
	// probe would visibly change for some seconds after it has come into view. Others that have waited even longer still get
	// their turn while the camera moves
	uint TurnClass(uint updates, bool first, float seconds)
	{
		static const float LONG = 4.0;
		uint waited = WaitClass(seconds);
		if (first && updates < FIRST_UPDATES)
			waited = max(waited, WaitClass(LONG) + FIRST_UPDATES - updates);
		return updates == 0 ? WAIT_CLASSES - 1 : waited;
	}

	bool FewRays()
	{
		return CountsRW[Counter(PLACED, 0)] > FEW_ABOVE;
	}

	// Finds how long a probe must have waited for an update, so that as many are due as the budget allows, from the counts
	// of the last frame
	void ChooseClass(out uint chosen, out float share)
	{
		static const uint LAST = WAIT_CLASSES - 1;
		// New probes are traced in any case and leave less for the others, which may have to wait. Only those of the last class
		// keep up to half of the budget, as they have no light of their own that is right
		float urgent = float(CountsRW[Counter(WAITS + LAST, 1)]);
		float budget = max(UpdateBudget - float(CountsRW[Counter(PLACED, 0)]), min(urgent, 0.5 * UpdateBudget)), found = 0.0, count = 0.0;
		// A sudden change of all light may take more
		if (Restart || urgent > UpdateBudget)
			budget *= 2.0;
		// From the longest wait down to the class that exceeds the budget. AMD's driver loses the class if it is picked by a
		// condition in a loop over all of them
		chosen = WAIT_CLASSES;
		[loop] do
		{
			chosen--;
			found += count;
			count = float(CountsRW[Counter(WAITS + chosen, 1)]);
		}
		while (chosen > 0 && found + count < budget);
		share = saturate((budget - found) / max(count, 1.0));
		// In the frame of such a change, all probes move to the last class, which the counts do not show yet
		if (Restart) {
			chosen = LAST;
			share = saturate(budget / float(max(POOL - FreeProbesRW[0], 1)));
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
		uint info = ProbeInfoRW[probe], grid = ProbeGrid(info);
		int3 base = GridBases[grid].xyz;
		float3 away = abs(float3(coord) * GridSpacing(grid) - GridEye);
		bool seen = Frame - ProbeUse[probe] <= Frame - OldestProbeUse;
		bool inWindow = all(coord >= base) && all(coord < base + GRID_SIDE), near = grid == 0 && all(coord >= NearCorner) && all(coord < NearCorner + NEAR_COUNTS);
		// A point outside the grid shares its table entry with one inside, whose probe may only be placed after this
		if (!inWindow || !(seen || near)) {
			Release(probe, TablePlace(coord, grid));
			return;
		}

		if (Restart == 1)
			info &= ~(PROBE_UPDATES << PROBE_UPDATES_SHIFT | PROBE_MOVES << PROBE_MOVES_SHIFT);
		if (Restart)
			info |= PROBE_RELIT;
		// Arms and held items read the probes around the camera but do not mark them
		float rate = 1.0 / float(grid + 1);
		if (!seen && any(away > 2.0 * Spacing))
			rate *= HIDDEN_RATE;
		if (info & PROBE_INACTIVE)
			rate *= HIDDEN_RATE;
		float seconds = ProbeAgeRW[probe];
		ProbeAgeRW[probe] = seconds + FrameTime;

		// New probes are traced at once. Those that were moved or whose light has jumped have light already and go first among
		// the others. All others take turns: the one that has waited longest comes next, with half the wait in the second grid and a
		// third in the third. The first updates of probes on screen count as long waits, see TurnClass
		bool placed = !(info & PROBE_TRACED), few = FewRays();
		// A probe that keeps moving between two surfaces starts again with every move, and would always come first
		bool first = seen && !(info & PROBE_INACTIVE) && (info >> PROBE_MOVES_SHIFT & PROBE_MOVES) < PROBE_MOVES;
		uint updates = info & PROBE_RELIT ? 0 : info >> PROBE_UPDATES_SHIFT & PROBE_UPDATES;
		// The wait up to the last frame, as ChooseClass has counted it. With the time of this frame, a long one would make too many
		// due, and be followed by another long one
		uint waited = TurnClass(updates, first, seconds * rate), slot = MOST_RAYS, order;
		seconds += FrameTime;
		bool due = placed || (!few && (waited > GroupClass || (waited == GroupClass && HashFloat(probe + Hash(Frame)) < GroupShare)));
		// When the camera turns, many have suddenly waited long for their new rate. The rest stays due
		[branch] if (due && !placed)
		{
			InterlockedAdd(CountsRW[Counter(DUE, 0)], 1, order);
			due = float(order) < 2.0 * UpdateBudget;
		}
		uint capacity = MOST_RAYS / (few ? FEW_RAYS : RAYS_PER_PROBE);
		[branch] if (due)
			InterlockedAdd(TraceArgumentsRW[3], 1, slot);
		// Those that do not fit into the list stay due
		[branch] if (slot < capacity)
		{
			TraceListRW[slot] = probe | (few ? LISTED_FEW : 0);
			InterlockedAdd(TraceArgumentsRW[0], (few ? FEW_RAYS : RAYS_PER_PROBE) / GROUP);
			InterlockedAdd(CountsRW[Counter(TRACED, 0)], 1);
			// A few rays only give a first impression, which the next update replaces
			if (few)
				info |= PROBE_ROUGH;
			seconds = 0.0;
			updates = few ? 0 : updates + 1;
		}
		InterlockedAdd(CountsRW[Counter(WAITS + TurnClass(updates, first, seconds * rate), 0)], 1);
		ProbeInfoRW[probe] = info;
		InterlockedAdd(CountsRW[Counter(WAITING, 0)], updates == 0 ? 1 : 0);
		InterlockedAdd(CountsRW[Counter(SEEN, 0)], seen ? 1 : 0);
		InterlockedAdd(CountsRW[Counter(RATES, 0)], uint(rate * RATE_SCALE));
	}
}

// Releases probes that left their grid or are not needed anymore, and selects the ones to trace: all new ones, and as many of
// the others as the budget allows
[numthreads(64, 1, 1)] void main(uint probe : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	if (thread == 0)
		RTGI::ChooseClass(GroupClass, GroupShare);
	GroupMemoryBarrierWithGroupSync();
	RTGI::Schedule(probe);
}
