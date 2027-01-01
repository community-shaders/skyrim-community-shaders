#include "RTGI/Common.hlsli"

StructuredBuffer<uint> ProbeUse : register(t0);
RWStructuredBuffer<uint> ProbeInfoRW : register(u0);
RWStructuredBuffer<float> ProbeAgeRW : register(u1);  // Seconds since the last update
RWStructuredBuffer<uint> TraceListRW : register(u2);  // The updates, see ListProbe
RWStructuredBuffer<uint> RayGroupsRW : register(u3);  // Their groups of rays
RWBuffer<uint> TraceArgumentsRW : register(u4);       // Dispatch arguments of the trace, and of one group per probe
RWStructuredBuffer<uint> CountsRW : register(u5);

groupshared uint GroupClass;  // Probes that have waited longer than this class are updated, and this share of it
groupshared float GroupShare;
groupshared float GroupBudget;  // Groups of rays for probes that are not new
groupshared float GroupWhole;   // And for whole updates of new ones

namespace RTGI
{
	static const float HIDDEN_RATE = 0.25;  // Of probes that the screen does not use, and of those inside geometry on top
	static const uint FIRST_UPDATES = 4;    // Of a new probe, which are averaged. See History

	// Eight classes per doubling of the wait
	uint WaitClass(float seconds)
	{
		static const float SHORTEST = 0.0625;
		return uint(clamp(8.0 * log2(max(seconds, SHORTEST) / SHORTEST), 0.0, float(WAIT_CLASSES - 2)));
	}

	// The class of a probe, of which the highest comes first. Probes with fewer than FIRST_UPDATES updates count as if they had
	// waited for long: the light of a single one is noisy, and if the others only took their regular turns, a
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

	// Finds how long a probe must have waited for an update, so that as many are due as the budget allows, from the counts
	// of the last frame
	void ChooseClass(float budget, out uint chosen, out float share)
	{
		float found = 0.0, count = 0.0;
		// From the longest wait down to the class that exceeds the budget. AMD's driver loses the class if it is picked by a
		// condition in a loop over all of them
		chosen = WAIT_CLASSES;
		[loop] do
		{
			chosen--;
			found += count;
			count = float(CountsRW[Counter(COUNT_WAITS + chosen, 1)]);
		}
		while (chosen > 0 && found + count < budget);
		share = saturate((budget - found) / max(count, 1.0));
	}

	void Schedule(uint probe)
	{
		uint2 cell = ProbeCell[probe];
		if (!(cell.y & CELL_HELD))
			return;
		uint info = ProbeInfoRW[probe], grid = ProbeGrid(info);
		float3 place = float3(UnpackCell(cell)) * GridSpacing(grid);
		if (Restart == 1)
			info &= ~(PROBE_UPDATES << PROBE_UPDATES_SHIFT | PROBE_MOVES << PROBE_MOVES_SHIFT);
		if (Restart == 1 || Restart == 2)
			info |= PROBE_RELIT;
		bool seen = Frame - ProbeUse[probe] <= KEPT_FRAMES;
		// Arms and held items read the probes around the camera but do not mark them
		float rate = 1.0 / float(grid + 1);
		if (!seen && any(abs(place - GridEye) > 2.0 * Spacing))
			rate *= HIDDEN_RATE;
		if (info & PROBE_INSIDE)
			rate *= HIDDEN_RATE;
		// A probe that keeps moving between two surfaces starts again with every move, and would always come first
		bool first = seen && !(info & PROBE_INSIDE) && (info >> PROBE_MOVES_SHIFT & PROBE_MOVES) < PROBE_MOVES;
		uint updates = info & PROBE_RELIT ? 0 : info >> PROBE_UPDATES_SHIFT & PROBE_UPDATES;
		float seconds = ProbeAgeRW[probe];
		// The wait up to the last frame, as ChooseClass has counted it. With the time of this frame, a long one would make too many
		// due, and be followed by another long one
		uint waited = TurnClass(updates, first, seconds * rate);
		seconds += Restart == 3 ? 0.0 : FrameTime;
		ProbeAgeRW[probe] = seconds;

		// New probes are traced in any case, but those beyond the budget only with few rays. Those that were moved or whose light has
		// jumped have light already and go first among the others. All others take turns: the one that has waited longest comes
		// next, with half the wait in the second grid, a third in the third and so on. The first updates of probes on screen
		// count as long waits, see TurnClass. When all light has changed, all are updated, in as many rounds as it takes
		uint wanted = WantedRays(place) / RAY_GROUP, groups = wanted, before;
		bool due = true;
		[branch] if (!(info & PROBE_TRACED))
		{
			InterlockedAdd(CountsRW[Counter(COUNT_WHOLE, 0)], wanted, before);
			groups = Restart || float(before + wanted) <= GroupWhole ? wanted : FEW_RAYS / RAY_GROUP;
		}
		else if (Restart)
			due = info & PROBE_RELIT;
		else
		{
			due = waited > GroupClass || (waited == GroupClass && HashFloat(probe + Hash(Frame)) < GroupShare);
			// When the camera turns, many have suddenly waited long for their new rate. The rest stays due
			[branch] if (due)
			{
				InterlockedAdd(CountsRW[Counter(COUNT_DUE, 0)], groups, before);
				due = float(before + groups) <= GroupBudget;
			}
		}
		uint group = MOST_GROUPS, entry;
		[branch] if (due)
			InterlockedAdd(CountsRW[Counter(COUNT_LISTED, 0)], groups, group);
		// Those for which there is no room stay due
		[branch] if (group + groups <= MOST_GROUPS)
		{
			bool few = groups == FEW_RAYS / RAY_GROUP;
			InterlockedAdd(TraceArgumentsRW[3], 1, entry);
			TraceListRW[entry] = ListProbe(probe, few, group);
			[loop] for (uint i = 0; i < groups; i++)
				RayGroupsRW[group + i] = ListProbe(probe, few, i);
			InterlockedMax(TraceArgumentsRW[0], group + groups);
			info = info & ~PROBE_FEW | PROBE_LISTED | (few ? PROBE_FEW : 0);
			seconds = 0.0;
			updates = groups < wanted ? 0 : updates + 1;
		}
		InterlockedAdd(CountsRW[Counter(COUNT_WAITS + TurnClass(updates, first, seconds * rate), 0)], wanted);
		ProbeInfoRW[probe] = info;
		InterlockedAdd(CountsRW[Counter(COUNT_SEEN, 0)], seen ? 1 : 0);
	}
}

// Selects the probes to trace: all new ones, and as many of the others as the budget allows
[numthreads(64, 1, 1)] void main(uint probe : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	if (thread == 0) {
		float budget = max(RTGI::UpdateBudget - float(CountsRW[RTGI::Counter(RTGI::COUNT_NEW, 0)]), 0.0);
		GroupBudget = budget;
		// Every new probe needs at least one group of rays
		static const float REST = 1.0 - float(RTGI::FEW_RAYS) / float(RTGI::RAYS_PER_PROBE);
		GroupWhole = min(RTGI::UpdateBudget, (float(RTGI::MOST_GROUPS) - float(CountsRW[RTGI::Counter(RTGI::COUNT_PLACED, 0)])) / REST);
		RTGI::ChooseClass(budget, GroupClass, GroupShare);
	}
	GroupMemoryBarrierWithGroupSync();
	RTGI::Schedule(probe);
}
